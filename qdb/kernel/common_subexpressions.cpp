#include <qdb/kernel/common_subexpressions.h>

#include <qdb/kernel/builder.h>
#include <qdb/kernel/gen.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace NQdb {
namespace NKernel {

namespace {

using namespace NQumir::NAst;
using namespace NQumir::NAst::NLiterals;

// How a node runs when its parent does.
enum class EEdge : uint8_t {
    Always,
    // An arm of an if.
    Sometimes,
    // The right operand of && or ||: after the left one, when that does not decide.
    AfterLeft,
};

struct TNode {
    TExprPtr* Slot = nullptr;
    int32_t Parent = -1;
    EEdge Edge = EEdge::Always;
    // The pre-order index past the subtree. Children run in pre-order, so the earlier
    // siblings of a node fill the indices between its parent and itself.
    uint32_t End = 0;
    // Equal for equal values; 0 for a node that is not a pure value.
    uint32_t Value = 0;
    // Computes something: an operator, a call or a branch.
    bool Costly = false;
};

void Append(std::string& key, uint64_t value)
{
    key.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

void Append(std::string& key, const std::string& text)
{
    Append(key, text.size());
    key += text;
}

// && or || (0 for any other node).
uint64_t LogicalOperator(const TExprPtr& expr)
{
    auto binary = TMaybeNode<TBinaryExpr>(expr);
    if (!binary || (binary.Cast()->Operator != "&&"_op && binary.Cast()->Operator != "||"_op)) {
        return 0;
    }
    return binary.Cast()->Operator;
}

// The variables `expr` reads that it does not declare itself. Its variables are statements
// of its blocks (TRepeats::Visit).
void CollectFree(const TExprPtr& expr, std::vector<std::string>& declared, std::unordered_set<std::string>& free)
{
    if (auto ident = TMaybeNode<TIdentExpr>(expr)) {
        if (std::ranges::find(declared, ident.Cast()->Name) == declared.end()) {
            free.insert(ident.Cast()->Name);
        }
        return;
    }
    const auto scope = declared.size();
    auto children = expr->Children();
    if (TMaybeNode<TCallExpr>(expr)) {
        children = children.subspan(TCallExpr::ArgsOffset);
    }
    for (const auto& child : children) {
        if (child) {
            CollectFree(child, declared, free);
        }
    }
    if (auto var = TMaybeNode<TVarStmt>(expr)) {
        declared.push_back(var.Cast()->Name);
    } else if (TMaybeNode<TBlockExpr>(expr)) {
        declared.resize(scope);
    }
}

// Value numbering of one region, in evaluation order. A variable bound by (var x = e) has
// the number of e, so the equal subtrees of two expansions that name their temporaries
// alike, or differently, get one number.
class TRepeats {
public:
    explicit TRepeats(TExprPtr& root)
        : Root_(root)
    {}

    // Binds the repeats of one numbering whose rewrites do not overlap; the count of them.
    // A repeat inside a rewritten one waits for the next round, so rounds follow nesting depth.
    size_t BindRound(uint32_t& counter)
    {
        Nodes_.clear();
        Numbers_.clear();
        Locals_.clear();
        Outer_.clear();
        Seen_.clear();
        Claimed_.clear();
        Hoisted_.clear();
        Next_ = 1;
        Plain_ = true;
        Visit(Root_, -1, EEdge::Always);
        // A construct the numbering does not model (a loop, a return, a node reached twice)
        // leaves the region as is.
        if (!Plain_) {
            return 0;
        }
        std::unordered_map<uint32_t, std::vector<uint32_t>> occurrences;
        for (uint32_t i = 0; i < Nodes_.size(); ++i) {
            if (Nodes_[i].Value && Nodes_[i].Costly && !TMaybeNode<TVarStmt>(*Nodes_[i].Slot)) {
                occurrences[Nodes_[i].Value].push_back(i);
            }
        }
        std::vector<const std::vector<uint32_t>*> repeated;
        for (const auto& [value, nodes] : occurrences) {
            if (nodes.size() > 1) {
                repeated.push_back(&nodes);
            }
        }
        // The largest first: its binding takes the repeats inside it along.
        std::ranges::sort(repeated, [&](const auto* left, const auto* right) {
            const auto leftSize = Nodes_[left->front()].End - left->front();
            const auto rightSize = Nodes_[right->front()].End - right->front();
            return leftSize != rightSize ? leftSize > rightSize : left->front() < right->front();
        });
        std::vector<TBinding> bindings;
        for (const auto* nodes : repeated) {
            for (size_t i = 0; i + 1 < nodes->size(); ++i) {
                if (auto binding = Decide((*nodes)[i], std::span(*nodes).subspan(i + 1))) {
                    binding->Name = "__cse" + std::to_string(counter++);
                    bindings.push_back(std::move(*binding));
                    break;
                }
            }
        }
        // Every binding is decided on the region as numbered: a rewrite frees its members.
        std::vector<TInsert> inserts;
        for (const auto& binding : bindings) {
            Apply(binding, inserts);
        }
        // Each before its statement, in the order the leaders ran.
        std::ranges::sort(inserts, [](const TInsert& left, const TInsert& right) {
            return std::tie(left.Block, left.Position, left.Leader) > std::tie(right.Block, right.Position, right.Leader);
        });
        for (auto& insert : inserts) {
            insert.Block->Stmts.insert(insert.Block->Stmts.begin() + insert.Position, std::move(insert.Binding));
        }
        return bindings.size();
    }

private:
    // A repeat to bind: the leader, the occurrences that read it, and where it is bound.
    struct TBinding {
        uint32_t Leader = 0;
        std::vector<uint32_t> Members;
        uint32_t Anchor = 0;
        int32_t Split = -1;
        bool InBlock = false;
        std::string Name;
    };

    // A binding put before a statement once the round's rewrites are done.
    struct TInsert {
        TBlockExpr* Block = nullptr;
        size_t Position = 0;
        uint32_t Leader = 0;
        TExprPtr Binding;
    };

    // Whether no binding of this round rewrites a node of [begin, end).
    bool Unclaimed(uint32_t begin, uint32_t end) const
    {
        auto it = Claimed_.lower_bound(end);
        return it == Claimed_.begin() || std::prev(it)->second <= begin;
    }

    uint32_t Number(const std::string& key)
    {
        auto [it, inserted] = Numbers_.try_emplace(key, Next_);
        if (inserted) {
            ++Next_;
        }
        return it->second;
    }

    uint32_t Lookup(const std::string& name)
    {
        for (auto it = Locals_.rbegin(); it != Locals_.rend(); ++it) {
            if (it->first == name) {
                return it->second;
            }
        }
        auto [it, inserted] = Outer_.try_emplace(name, Next_);
        if (inserted) {
            ++Next_;
        }
        return it->second;
    }

    void Assign(const std::string& name)
    {
        for (auto it = Locals_.rbegin(); it != Locals_.rend(); ++it) {
            if (it->first == name) {
                it->second = Next_++;
                return;
            }
        }
        Outer_[name] = Next_++;
    }

    uint32_t Visit(TExprPtr& slot, int32_t parent, EEdge edge)
    {
        const auto index = static_cast<uint32_t>(Nodes_.size());
        Nodes_.push_back({.Slot = &slot, .Parent = parent, .Edge = edge});
        TExpr* expr = slot.Get();
        // A binding rewrites the slot of each occurrence, so a node must have one.
        if (!Seen_.insert(expr).second) {
            Plain_ = false;
            return 0;
        }
        std::string key;
        Append(key, expr->Kind);
        Append(key, reinterpret_cast<uintptr_t>(expr->Type));
        bool pure = true;
        bool costly = false;
        auto child = [&](TExprPtr& node, EEdge childEdge) {
            const auto childIndex = Nodes_.size();
            const auto value = Visit(node, static_cast<int32_t>(index), childEdge);
            pure = pure && value != 0;
            costly = costly || Nodes_[childIndex].Costly;
            Append(key, value);
            return value;
        };
        uint32_t value = 0;
        if (auto ident = TMaybeNode<TIdentExpr>(expr)) {
            value = Lookup(ident.Cast()->Name);
        } else if (auto number = TMaybeNode<TNumberExpr>(expr)) {
            Append(key, number.Cast()->IsFloat());
            Append(key, number.Cast()->IsFloat()
                ? std::bit_cast<uint64_t>(number.Cast()->FloatValue)
                : static_cast<uint64_t>(number.Cast()->IntValue));
        } else if (auto string = TMaybeNode<TStringLiteralExpr>(expr)) {
            Append(key, string.Cast()->Value);
        } else if (auto binary = TMaybeNode<TBinaryExpr>(expr)) {
            Append(key, binary.Cast()->Operator);
            child(binary.Cast()->Left(), EEdge::Always);
            child(binary.Cast()->Right(), LogicalOperator(slot) ? EEdge::AfterLeft : EEdge::Always);
            costly = true;
        } else if (auto unary = TMaybeNode<TUnaryExpr>(expr)) {
            Append(key, unary.Cast()->Operator);
            child(unary.Cast()->Operand, EEdge::Always);
            costly = true;
        } else if (auto call = TMaybeNode<TCallExpr>(expr)) {
            auto callee = TMaybeNode<TIdentExpr>(call.Cast()->Callee());
            if (!callee) {
                Plain_ = false;
                return 0;
            }
            Append(key, callee.Cast()->Name);
            for (auto& arg : call.Cast()->Args()) {
                child(arg, EEdge::Always);
            }
            costly = callee.Cast()->Name != "qdb_sql_null";
        } else if (TMaybeNode<TCastExpr>(expr) || TMaybeNode<TBitcastExpr>(expr)) {
            child(expr->MutableChildren().front(), EEdge::Always);
        } else if (auto field = TMaybeNode<TFieldAccessExpr>(expr)) {
            Append(key, field.Cast()->FieldName);
            child(field.Cast()->Object, EEdge::Always);
        } else if (auto record = TMaybeNode<TStructConstructExpr>(expr)) {
            for (const auto& name : record.Cast()->FieldNames) {
                Append(key, name);
            }
            for (auto& value : record.Cast()->Fields) {
                child(value, EEdge::Always);
            }
        } else if (auto branch = TMaybeNode<TIfExpr>(expr)) {
            child(branch.Cast()->Cond(), EEdge::Always);
            child(branch.Cast()->Then(), EEdge::Sometimes);
            if (branch.Cast()->Else()) {
                child(branch.Cast()->Else(), EEdge::Sometimes);
            }
            costly = true;
        } else if (auto block = TMaybeNode<TBlockExpr>(expr)) {
            const auto scope = Locals_.size();
            for (auto& stmt : block.Cast()->Stmts) {
                child(stmt, EEdge::Always);
            }
            Locals_.resize(scope);
        } else if (auto var = TMaybeNode<TVarStmt>(expr)) {
            // A variable is a statement of a block, which ends its scope.
            if (parent < 0 || !TMaybeNode<TBlockExpr>(*Nodes_[parent].Slot) ||
                var.Cast()->Operands.size() > TVarStmt::BoundsOffset)
            {
                Plain_ = false;
                return 0;
            }
            // Only (var x = e) binds a value; a declared type may convert it.
            const auto init = var.Cast()->Init() ? child(var.Cast()->Init(), EEdge::Always) : 0;
            pure = pure && init != 0 && !var.Cast()->Type;
            Locals_.emplace_back(var.Cast()->Name, pure ? init : Next_++);
        } else if (auto assign = TMaybeNode<TAssignExpr>(expr)) {
            child(assign.Cast()->Value, EEdge::Always);
            Assign(assign.Cast()->Name);
            pure = false;
        } else if (TMaybeNode<TIndexExpr>(expr)) {
            // A memory read is not merged: the region may write the memory in between.
            for (auto& operand : expr->MutableChildren()) {
                child(operand, EEdge::Always);
            }
            pure = false;
        } else {
            Plain_ = false;
            return 0;
        }
        if (!value && pure) {
            value = Number(key);
        }
        Nodes_[index].End = static_cast<uint32_t>(Nodes_.size());
        Nodes_[index].Value = value;
        Nodes_[index].Costly = costly;
        return value;
    }

    // The nodes from below `anchor` down to `node`.
    std::vector<uint32_t> Path(uint32_t anchor, uint32_t node) const
    {
        std::vector<uint32_t> path;
        for (auto n = node; n != anchor; n = static_cast<uint32_t>(Nodes_[n].Parent)) {
            path.push_back(n);
        }
        std::ranges::reverse(path);
        return path;
    }

    // Whether the end of `path` runs whenever `anchor` does. In a chain of one && (or ||)
    // operator an operand runs after the ones before it; `split` is then the link whose
    // right operand starts the path's run, where the chain is split (Bind).
    bool Runs(uint32_t anchor, const std::vector<uint32_t>& path, int32_t& split) const
    {
        split = -1;
        for (size_t i = 0; i < path.size(); ++i) {
            const auto edge = Nodes_[path[i]].Edge;
            if (edge == EEdge::Always) {
                continue;
            }
            if (edge == EEdge::Sometimes || split >= 0 || i == 0) {
                return false;
            }
            const auto op = LogicalOperator(*Nodes_[anchor].Slot);
            for (size_t j = 0; j < i; ++j) {
                if (!op || LogicalOperator(*Nodes_[path[j]].Slot) != op) {
                    return false;
                }
            }
            split = Nodes_[path[i]].Parent;
        }
        return true;
    }

    std::optional<TBinding> Decide(uint32_t leader, std::span<const uint32_t> later)
    {
        // The later occurrences that run only after the leader, and the shallowest of
        // their common ancestors with it: the leader runs whenever that anchor does.
        TBinding binding{.Leader = leader};
        int32_t anchor = -1;
        for (const auto member : later) {
            auto common = Nodes_[member].Parent;
            while (!(static_cast<uint32_t>(common) <= leader && leader < Nodes_[common].End)) {
                common = Nodes_[common].Parent;
            }
            int32_t split = -1;
            if (member < Nodes_[leader].End || !Runs(common, Path(common, leader), split)) {
                continue;
            }
            binding.Members.push_back(member);
            anchor = anchor < 0 ? common : std::min(anchor, common);
        }
        if (binding.Members.empty()) {
            return std::nullopt;
        }
        binding.Anchor = static_cast<uint32_t>(anchor);
        const auto path = Path(binding.Anchor, leader);
        Runs(binding.Anchor, path, binding.Split);
        binding.InBlock = TMaybeNode<TBlockExpr>(*Nodes_[anchor].Slot) && binding.Split < 0;

        // What the binding rewrites: in a block the leader and the members, else the anchor.
        std::vector<std::pair<uint32_t, uint32_t>> claims;
        if (binding.InBlock) {
            claims.emplace_back(leader, Nodes_[leader].End);
            for (const auto member : binding.Members) {
                claims.emplace_back(member, Nodes_[member].End);
            }
        } else {
            claims.emplace_back(binding.Anchor, Nodes_[anchor].End);
        }
        for (const auto& [begin, end] : claims) {
            if (!Unclaimed(begin, end)) {
                return std::nullopt;
            }
        }

        // The leader now runs before what preceded it in its statement (or the anchor, or the
        // split chain's part from it on): nothing there may change what it reads, and one of
        // the two must be total, so that a row raises the same error first. The leaders bound
        // before this statement already run before it, in order.
        size_t first = binding.InBlock ? 1 : 0;
        if (binding.Split >= 0) {
            first = static_cast<size_t>(std::ranges::find_if(path, [&](uint32_t node) {
                return Nodes_[node].Parent == binding.Split;
            }) - path.begin()) + 1;
        }
        const auto& expr = *Nodes_[leader].Slot;
        std::vector<std::string> declared;
        std::unordered_set<std::string> free;
        CollectFree(expr, declared, free);
        const bool total = IsTotal(expr);
        auto& hoisted = Hoisted_[binding.Anchor];
        for (size_t i = first; i < path.size(); ++i) {
            const auto parent = static_cast<uint32_t>(Nodes_[path[i]].Parent);
            for (auto sibling = parent + 1; sibling < path[i]; sibling = Nodes_[sibling].End) {
                if (!total && !IsTotal(*Nodes_[sibling].Slot, hoisted)) {
                    return std::nullopt;
                }
                for (auto node = sibling; node < Nodes_[sibling].End; ++node) {
                    const auto& stmt = *Nodes_[node].Slot;
                    auto var = TMaybeNode<TVarStmt>(stmt);
                    auto assign = TMaybeNode<TAssignExpr>(stmt);
                    if ((var && free.contains(var.Cast()->Name)) || (assign && free.contains(assign.Cast()->Name))) {
                        return std::nullopt;
                    }
                }
            }
        }
        for (const auto& [begin, end] : claims) {
            Claimed_.emplace(begin, end);
        }
        if (binding.InBlock) {
            hoisted.insert(expr.Get());
        }
        return binding;
    }

    void Apply(const TBinding& binding, std::vector<TInsert>& inserts)
    {
        const auto location = (*Nodes_[binding.Leader].Slot)->Location;
        for (const auto member : binding.Members) {
            *Nodes_[member].Slot = NQumir::MakeIntrusive<TIdentExpr>(location, binding.Name);
        }
        auto var = NQumir::MakeIntrusive<TVarStmt>(location, binding.Name, nullptr);
        var->Init() = std::move(*Nodes_[binding.Leader].Slot);
        *Nodes_[binding.Leader].Slot = NQumir::MakeIntrusive<TIdentExpr>(location, binding.Name);
        auto& anchorSlot = *Nodes_[binding.Anchor].Slot;
        if (binding.InBlock) {
            auto* block = TMaybeNode<TBlockExpr>(anchorSlot).Cast();
            auto statement = binding.Leader;
            while (static_cast<uint32_t>(Nodes_[statement].Parent) != binding.Anchor) {
                statement = static_cast<uint32_t>(Nodes_[statement].Parent);
            }
            inserts.push_back({
                .Block = block,
                .Position = static_cast<size_t>(Nodes_[statement].Slot - block->Stmts.data()),
                .Leader = binding.Leader,
                .Binding = std::move(var),
            });
        } else if (binding.Split >= 0) {
            // (op (op .. (op a b) ..) c) -> (op a (block binding (op .. (op b ..) .. c))): the
            // operands run in the same order and on the same rows.
            TExprPtr link = *Nodes_[binding.Split].Slot;
            auto& right = TMaybeNode<TBinaryExpr>(link).Cast()->Right();
            *Nodes_[binding.Split].Slot = right;
            right = NOz::Block({std::move(var), anchorSlot});
            anchorSlot = std::move(link);
        } else {
            anchorSlot = NOz::Block({std::move(var), anchorSlot});
        }
    }

    TExprPtr& Root_;
    std::vector<TNode> Nodes_;
    std::unordered_map<std::string, uint32_t> Numbers_;
    uint32_t Next_ = 1;
    // The variables in scope, innermost last, with the numbers of their values.
    std::vector<std::pair<std::string, uint32_t>> Locals_;
    std::unordered_map<std::string, uint32_t> Outer_;
    std::unordered_set<const TExpr*> Seen_;
    // The node ranges [begin, end) the bindings of this round rewrite, by begin.
    std::map<uint32_t, uint32_t> Claimed_;
    // The leaders of this round bound before their statement, by block.
    std::unordered_map<uint32_t, std::unordered_set<const TExpr*>> Hoisted_;
    bool Plain_ = true;
};

} // namespace

void EvaluateRepeatsOnce(TExprPtr& expr)
{
    if (!expr) {
        return;
    }
    uint32_t counter = 0;
    TRepeats repeats(expr);
    while (repeats.BindRound(counter) > 0) {
    }
}

} // namespace NKernel
} // namespace NQdb
