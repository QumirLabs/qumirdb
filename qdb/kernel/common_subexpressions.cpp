#include <qdb/kernel/common_subexpressions.h>

#include <qdb/kernel/builder.h>
#include <qdb/kernel/gen.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <span>
#include <string>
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

    // Binds one repeated subexpression to a local; false when none is left.
    bool BindOne(uint32_t& counter)
    {
        Nodes_.clear();
        Numbers_.clear();
        Locals_.clear();
        Outer_.clear();
        Next_ = 1;
        Plain_ = true;
        Visit(Root_, -1, EEdge::Always);
        // A construct the numbering does not model (a loop, a return) leaves the region as is.
        if (!Plain_) {
            return false;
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
        for (const auto* nodes : repeated) {
            for (size_t i = 0; i + 1 < nodes->size(); ++i) {
                if (Bind((*nodes)[i], std::span(*nodes).subspan(i + 1), counter)) {
                    return true;
                }
            }
        }
        return false;
    }

private:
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

    bool Bind(uint32_t leader, std::span<const uint32_t> later, uint32_t& counter)
    {
        // The later occurrences that run only after the leader, and the shallowest of
        // their common ancestors with it: the leader runs whenever that anchor does.
        std::vector<uint32_t> members;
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
            members.push_back(member);
            anchor = anchor < 0 ? common : std::min(anchor, common);
        }
        if (members.empty()) {
            return false;
        }
        const auto path = Path(anchor, leader);
        int32_t split = -1;
        Runs(anchor, path, split);
        const bool block = TMaybeNode<TBlockExpr>(*Nodes_[anchor].Slot) && split < 0;

        // The binding runs before the statement of the block that holds the leader, or
        // before the anchor (the split chain's part from the leader on). What ran before
        // the leader there then runs after it: no variable it reads may change there, and
        // one of the two must be total, so that a row error stays the same one.
        size_t first = block ? 1 : 0;
        if (split >= 0) {
            first = static_cast<size_t>(std::ranges::find_if(path, [&](uint32_t node) {
                return Nodes_[node].Parent == split;
            }) - path.begin()) + 1;
        }
        const auto& expr = *Nodes_[leader].Slot;
        std::vector<std::string> declared;
        std::unordered_set<std::string> free;
        CollectFree(expr, declared, free);
        const bool total = IsTotal(expr);
        for (size_t i = first; i < path.size(); ++i) {
            const auto parent = static_cast<uint32_t>(Nodes_[path[i]].Parent);
            for (auto sibling = parent + 1; sibling < path[i]; sibling = Nodes_[sibling].End) {
                if (!total && !IsTotal(*Nodes_[sibling].Slot)) {
                    return false;
                }
                for (auto node = sibling; node < Nodes_[sibling].End; ++node) {
                    const auto& stmt = *Nodes_[node].Slot;
                    auto var = TMaybeNode<TVarStmt>(stmt);
                    auto assign = TMaybeNode<TAssignExpr>(stmt);
                    if ((var && free.contains(var.Cast()->Name)) || (assign && free.contains(assign.Cast()->Name))) {
                        return false;
                    }
                }
            }
        }

        const auto location = expr->Location;
        const auto name = "__cse" + std::to_string(counter++);
        for (const auto member : members) {
            *Nodes_[member].Slot = NQumir::MakeIntrusive<TIdentExpr>(location, name);
        }
        auto binding = NQumir::MakeIntrusive<TVarStmt>(location, name, nullptr);
        binding->Init() = std::move(*Nodes_[leader].Slot);
        *Nodes_[leader].Slot = NQumir::MakeIntrusive<TIdentExpr>(location, name);
        auto& anchorSlot = *Nodes_[anchor].Slot;
        if (block) {
            auto& stmts = TMaybeNode<TBlockExpr>(anchorSlot).Cast()->Stmts;
            stmts.insert(stmts.begin() + (Nodes_[path.front()].Slot - stmts.data()), std::move(binding));
        } else if (split >= 0) {
            // (op (op .. (op a b) ..) c) -> (op a (block binding (op .. (op b ..) .. c))): the
            // operands run in the same order and on the same rows.
            TExprPtr link = *Nodes_[split].Slot;
            auto& right = TMaybeNode<TBinaryExpr>(link).Cast()->Right();
            *Nodes_[split].Slot = right;
            right = NOz::Block({std::move(binding), anchorSlot});
            anchorSlot = std::move(link);
        } else {
            anchorSlot = NOz::Block({std::move(binding), anchorSlot});
        }
        return true;
    }

    TExprPtr& Root_;
    std::vector<TNode> Nodes_;
    std::unordered_map<std::string, uint32_t> Numbers_;
    uint32_t Next_ = 1;
    // The variables in scope, innermost last, with the numbers of their values.
    std::vector<std::pair<std::string, uint32_t>> Locals_;
    std::unordered_map<std::string, uint32_t> Outer_;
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
    while (repeats.BindOne(counter)) {
    }
}

} // namespace NKernel
} // namespace NQdb
