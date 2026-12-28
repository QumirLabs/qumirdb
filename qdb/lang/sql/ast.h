#pragma once

#include <qumir/parser/ast.h>
#include <qumir/ptr.h>

#include <array>
#include <ranges>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace NQdb {
namespace NSql {

struct TSqlNode;

using TSqlNodePtr = NQumir::TIntrusivePtr<TSqlNode>;

template <class T>
using TSqlPtr = NQumir::TIntrusivePtr<T>;

// A node kind: up to 8 bytes of a name packed into an integer, as NAst::TExprNodeId.
using TSqlNodeId = NQumir::NAst::TOperator;

// Users create nodes only through MakeSql, so the pointer type is spelled here alone.
template <class T, class... TArgs>
TSqlPtr<T> MakeSql(TArgs&&... args) {
    return NQumir::MakeIntrusive<T>(std::forward<TArgs>(args)...);
}

// A SQL clause node. Like NAst::TExpr it keeps its children in itself and views
// them as spans, here two: clause nodes and expressions. An absent optional child
// is a null slot.
struct TSqlNode : NQumir::TRefCounted<TSqlNode> {
    TSqlNodeId Kind;

    explicit TSqlNode(TSqlNodeId kind)
        : Kind(kind)
    {}

    virtual ~TSqlNode() = default;

    // A holder only groups children of its parent, such as the items of a select
    // list, so it is no level of the tree that the nesting limit bounds.
    virtual bool IsHolder() const {
        return false;
    }

    virtual std::span<const TSqlNodePtr> Clauses() const {
        return {};
    }

    virtual std::span<const NQumir::NAst::TExprPtr> Exprs() const {
        return {};
    }
};

// Non-owning view of a node as kind T, or null, in the style of NAst::TMaybeNode:
// it succeeds only when the node's Kind is T::NodeId.
template <class T>
struct TMaybeNode {
    TMaybeNode(TSqlNode* node)
        : Node(node && T::NodeId == node->Kind
            ? static_cast<T*>(node)
            : nullptr)
    {}

    template <class U>
    TMaybeNode(const TSqlPtr<U>& node)
        : TMaybeNode(static_cast<TSqlNode*>(node.Get()))
    {}

    // A temporary owner would release the node before the view is used.
    template <class U>
    TMaybeNode(TSqlPtr<U>&& node) = delete;

    T* Cast() const {
        return Node;
    }

    operator bool() const {
        return Node != nullptr;
    }

    T* Node;
};

// The storage of a node's children, shared by all nodes: fixed children in
// std::array slots, a list in a std::vector.
template <size_t N>
using TClauseSlots = std::array<TSqlNodePtr, N>;
using TClauseList = std::vector<TSqlNodePtr>;
template <size_t N>
using TExprSlots = std::array<NQumir::NAst::TExprPtr, N>;

// Every concrete node derives from TSqlChildren and names itself as TNode, so its
// NodeId becomes its Kind.
template <class TNode, class TBase, class TClauseStorage, class TExprStorage>
struct TSqlChildren : TBase {
    TSqlChildren()
        : TBase(TNode::NodeId)
    {}

    TClauseStorage ClauseChildren{};
    TExprStorage ExprChildren{};

    std::span<const TSqlNodePtr> Clauses() const override {
        return ClauseChildren;
    }

    std::span<const NQumir::NAst::TExprPtr> Exprs() const override {
        return ExprChildren;
    }
};

template <class TNode, class TClauseStorage, class TExprStorage>
struct TSqlHolder : TSqlChildren<TNode, TSqlNode, TClauseStorage, TExprStorage> {
    bool IsHolder() const override {
        return true;
    }
};

// A slot seen as kind T: it reads as T* and, unless the node is const, takes a
// new child.
template <class T, class TSlot>
class TSlotView {
public:
    explicit TSlotView(TSlot& slot)
        : Slot_(slot)
    {}

    operator T*() const {
        return static_cast<T*>(Slot_.Get());
    }

    T* operator->() const {
        return *this;
    }

    const TSlotView& operator=(TSqlPtr<T> child) const
        requires (!std::is_const_v<TSlot>)
    {
        Slot_ = std::move(child);
        return *this;
    }

private:
    TSlot& Slot_;
};

template <class T, class TSlot>
TSlotView<T, TSlot> SlotAs(TSlot& slot) {
    return TSlotView<T, TSlot>(slot);
}

// A list of children seen as kind T, iterated as T*.
template <class T, class TList>
auto ListAs(TList& list) {
    return std::span(list) | std::views::transform([](const auto& child) {
        return static_cast<T*>(child.Get());
    });
}

enum ESetQuantifier {
    All,
    Distinct,
};

struct TIdentList;
struct TSqlQuery;

struct TSqlCte : TSqlHolder<TSqlCte, TClauseSlots<2>, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"Cte"};

    std::string Name;

    // optional column name list
    auto Columns(this auto& self) {
        return SlotAs<TIdentList>(self.ClauseChildren[0]);
    }

    auto Query(this auto& self) {
        return SlotAs<TSqlQuery>(self.ClauseChildren[1]);
    }
};

struct TSqlWithClause : TSqlHolder<TSqlWithClause, TClauseList, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"With"};

    bool Recursive = false;

    auto Ctes(this auto& self) {
        return ListAs<TSqlCte>(self.ClauseChildren);
    }
};

struct TSqlOrderItem : TSqlHolder<TSqlOrderItem, TClauseSlots<0>, TExprSlots<1>> {
    static constexpr TSqlNodeId NodeId{"OrdItem"};

    bool Desc = false;

    enum class ENullOrder {
        Default,
        First,
        Last
    };
    ENullOrder NullOrder = ENullOrder::Default;

    auto& Expr(this auto& self) {
        return self.ExprChildren[0];
    }
};

struct TSqlOrder : TSqlHolder<TSqlOrder, TClauseList, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"Order"};

    auto Items(this auto& self) {
        return ListAs<TSqlOrderItem>(self.ClauseChildren);
    }
};

struct TSqlSelectItem : TSqlHolder<TSqlSelectItem, TClauseSlots<0>, TExprSlots<1>> {
    static constexpr TSqlNodeId NodeId{"SelItem"};

    std::optional<std::string> Alias;
    // PostgreSQL-style aliases for fields flattened from a struct expression:
    // `SELECT expression AS (x, y, z)`.
    std::vector<std::string> ColumnAliases;

    // For "*" and "<qualified_name>.*". When Star is set, Expr and aliases are
    // unused; StarPrefix holds the optional qualifier (empty for a bare "*").
    bool Star = false;
    std::vector<std::string> StarPrefix;

    auto& Expr(this auto& self) {
        return self.ExprChildren[0];
    }
};

struct TSqlTableRef : TSqlNode {
    using TSqlNode::TSqlNode;

    std::optional<std::string> Alias;
};

struct TSqlTableName : TSqlChildren<TSqlTableName, TSqlTableRef, TClauseSlots<0>, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"TblName"};

    std::vector<std::string> Name; // schema.table
    // Of the first part; the nesting error of a CTE reference points here.
    NQumir::TLocation Location;
};

struct TSqlSubqueryTable : TSqlChildren<TSqlSubqueryTable, TSqlTableRef, TClauseSlots<2>, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"SubqTbl"};

    auto Query(this auto& self) {
        return SlotAs<TSqlQuery>(self.ClauseChildren[0]);
    }

    // optional column rename list
    auto ColumnAliases(this auto& self) {
        return SlotAs<TIdentList>(self.ClauseChildren[1]);
    }
};

struct TSqlHop : TSqlChildren<TSqlHop, TSqlTableRef, TClauseSlots<1>, TExprSlots<3>> {
    static constexpr TSqlNodeId NodeId{"Hop"};

    std::vector<std::string> TimeColumn;

    auto Input(this auto& self) {
        return SlotAs<TSqlTableRef>(self.ClauseChildren[0]);
    }

    auto& Slide(this auto& self) {
        return self.ExprChildren[0];
    }

    auto& Size(this auto& self) {
        return self.ExprChildren[1];
    }

    auto& Offset(this auto& self) {
        return self.ExprChildren[2];
    }
};

enum class ESqlJoinType {
    Inner,
    Left,
    Right,
    LeftSemi,
    RightSemi,
    Full,
    Cross,
};

struct TIdentList : TSqlChildren<TIdentList, TSqlNode, TClauseSlots<0>, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"Idents"};

    std::vector<std::string> Items;
};

struct TJoinCondition : TSqlHolder<TJoinCondition, TClauseSlots<1>, TExprSlots<1>> {
    static constexpr TSqlNodeId NodeId{"JoinCond"};

    auto UsingColumns(this auto& self) {
        return SlotAs<TIdentList>(self.ClauseChildren[0]);
    }

    auto& On(this auto& self) {
        return self.ExprChildren[0];
    }
};

struct TSqlJoin : TSqlChildren<TSqlJoin, TSqlTableRef, TClauseSlots<3>, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"Join"};

    ESqlJoinType Type = ESqlJoinType::Inner;

    // NATURAL: the join is USING over the columns both inputs share. The
    // location of the keyword reports a natural join with nothing to join on.
    bool Natural = false;
    NQumir::TLocation NaturalLocation;

    auto Left(this auto& self) {
        return SlotAs<TSqlTableRef>(self.ClauseChildren[0]);
    }

    auto Right(this auto& self) {
        return SlotAs<TSqlTableRef>(self.ClauseChildren[1]);
    }

    auto Condition(this auto& self) {
        return SlotAs<TJoinCondition>(self.ClauseChildren[2]);
    }
};

struct TSqlQuery : TSqlChildren<TSqlQuery, TSqlNode, TClauseSlots<3>, TExprSlots<2>> {
    static constexpr TSqlNodeId NodeId{"Query"};

    auto WithClause(this auto& self) {
        return SlotAs<TSqlWithClause>(self.ClauseChildren[0]);
    }

    // TSqlSelect / TSqlSetOp / TSqlQuery
    auto Body(this auto& self) {
        return SlotAs<TSqlNode>(self.ClauseChildren[1]);
    }

    auto OrderBy(this auto& self) {
        return SlotAs<TSqlOrder>(self.ClauseChildren[2]);
    }

    auto& Limit(this auto& self) {
        return self.ExprChildren[0];
    }

    auto& Offset(this auto& self) {
        return self.ExprChildren[1];
    }
};

struct TSqlSelectList : TSqlHolder<TSqlSelectList, TClauseList, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"SelList"};

    // Leading items a rewrite adds for outputs of its own, such as the correlation
    // keys of a decorrelated subquery. SQL positions do not count them.
    size_t HelperItems = 0;

    auto Items(this auto& self) {
        return ListAs<TSqlSelectItem>(self.ClauseChildren);
    }
};

struct TSqlFrameBound : TSqlChildren<TSqlFrameBound, TSqlNode, TClauseSlots<0>, TExprSlots<1>> {
    static constexpr TSqlNodeId NodeId{"FrmBound"};

    enum class EType {
        UnboundedPreceding,
        Preceding,
        CurrentRow,
        Following,
        UnboundedFollowing
    };
    EType Type;

    // optional expression for PRECEDING / FOLLOWING
    auto& Expr(this auto& self) {
        return self.ExprChildren[0];
    }

    explicit TSqlFrameBound(EType type, NQumir::NAst::TExprPtr expr)
        : Type(type)
    {
        Expr() = std::move(expr);
    }
};

struct TSqlWindowFrame : TSqlChildren<TSqlWindowFrame, TSqlNode, TClauseSlots<2>, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"WinFrame"};

    enum class EType {
        Rows,
        Range
    };
    EType Type;

    auto Start(this auto& self) {
        return SlotAs<TSqlFrameBound>(self.ClauseChildren[0]);
    }

    // optional; defaults to CURRENT ROW
    auto End(this auto& self) {
        return SlotAs<TSqlFrameBound>(self.ClauseChildren[1]);
    }

    explicit TSqlWindowFrame(EType type, TSqlPtr<TSqlFrameBound> start, TSqlPtr<TSqlFrameBound> end)
        : Type(type)
    {
        Start() = std::move(start);
        End() = std::move(end);
    }
};

struct TSqlWindowSpec : TSqlChildren<TSqlWindowSpec, TSqlNode, TClauseSlots<2>, TExprSlots<1>> {
    static constexpr TSqlNodeId NodeId{"WinSpec"};

    // optional "PARTITION" "BY" <expr_list>
    auto& PartitionBy(this auto& self) {
        return self.ExprChildren[0];
    }

    // optional
    auto OrderBy(this auto& self) {
        return SlotAs<TSqlOrder>(self.ClauseChildren[0]);
    }

    // optional
    auto Frame(this auto& self) {
        return SlotAs<TSqlWindowFrame>(self.ClauseChildren[1]);
    }

    explicit TSqlWindowSpec(
        NQumir::NAst::TExprPtr partitionBy,
        TSqlPtr<TSqlOrder> orderBy,
        TSqlPtr<TSqlWindowFrame> frame)
    {
        PartitionBy() = std::move(partitionBy);
        OrderBy() = std::move(orderBy);
        Frame() = std::move(frame);
    }
};

// One ORDER BY key of a window; the key expression is in TWindowExpr::Operands.
struct TWindowOrder {
    bool Desc = false;
    TSqlOrderItem::ENullOrder NullOrder = TSqlOrderItem::ENullOrder::Default;
};

// `Expr OVER (...)`. The node keeps every expression in Operands, so that
// Children() is one span: Expr, PARTITION BY (optional), the ORDER BY keys,
// then the offsets of the PRECEDING/FOLLOWING frame bounds.
struct TWindowExpr : NQumir::NAst::TExpr {
    static constexpr NQumir::NAst::TExprNodeId NodeId{"WinExpr"};

    std::vector<NQumir::NAst::TExprPtr> Operands;
    bool HasPartitionBy = false;
    std::vector<TWindowOrder> Order;
    TSqlWindowFrame::EType FrameType = TSqlWindowFrame::EType::Range;
    TSqlFrameBound::EType FrameStart = TSqlFrameBound::EType::UnboundedPreceding;
    std::optional<TSqlFrameBound::EType> FrameEnd; // BETWEEN form only

    // A window call is located at its function call.
    TWindowExpr(NQumir::NAst::TExprPtr expr, const TSqlWindowSpec& spec);

    auto& Expr(this auto& self) {
        return self.Operands[0];
    }

    NQumir::NAst::TExprPtr PartitionBy() const {
        return HasPartitionBy ? Operands[1] : nullptr;
    }

    auto OrderKeys(this auto& self) {
        return std::span(self.Operands).subspan(1 + self.HasPartitionBy, self.Order.size());
    }

    // The offset of a PRECEDING/FOLLOWING bound, null for the other bounds.
    NQumir::NAst::TExprPtr FrameStartOffset() const;
    NQumir::NAst::TExprPtr FrameEndOffset() const;

    std::span<const NQumir::NAst::TExprPtr> Children() const override {
        return Operands;
    }

    std::span<NQumir::NAst::TExprPtr> MutableChildren() override {
        return Operands;
    }
};

struct TSqlRollUp : TSqlChildren<TSqlRollUp, TSqlNode, TClauseSlots<0>, TExprSlots<1>> {
    static constexpr TSqlNodeId NodeId{"RollUp"};

    // BlockExpr
    auto& List(this auto& self) {
        return self.ExprChildren[0];
    }

    explicit TSqlRollUp(NQumir::NAst::TExprPtr list) {
        List() = std::move(list);
    }
};

struct TSqlCube : TSqlChildren<TSqlCube, TSqlNode, TClauseSlots<0>, TExprSlots<1>> {
    static constexpr TSqlNodeId NodeId{"Cube"};

    // BlockExpr
    auto& List(this auto& self) {
        return self.ExprChildren[0];
    }

    explicit TSqlCube(NQumir::NAst::TExprPtr list) {
        List() = std::move(list);
    }
};

struct TSqlGroupingExprOrList : TSqlChildren<TSqlGroupingExprOrList, TSqlNode, TClauseSlots<0>, TExprSlots<1>> {
    static constexpr TSqlNodeId NodeId{"GrpExpr"};

    // BlockExpr for a list, or a single expr
    auto& List(this auto& self) {
        return self.ExprChildren[0];
    }

    explicit TSqlGroupingExprOrList(NQumir::NAst::TExprPtr list) {
        List() = std::move(list);
    }
};

struct TSqlGroupingSet : TSqlChildren<TSqlGroupingSet, TSqlNode, TClauseList, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"GrpSet"};

    // TSqlGroupingExprOrList or TSqlRollUp or TSqlCube
    auto Items(this auto& self) {
        return ListAs<TSqlNode>(self.ClauseChildren);
    }
};

struct TSqlGroupBy : TSqlHolder<TSqlGroupBy, TClauseList, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"GroupBy"};

    // TSqlGroupingExprOrList or
    // TSqlRollUp or
    // TSqlCube or
    // TSqlGroupingSet
    auto Items(this auto& self) {
        return ListAs<TSqlNode>(self.ClauseChildren);
    }
};

struct TSqlFrom : TSqlHolder<TSqlFrom, TClauseList, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"From"};

    auto Items(this auto& self) {
        return ListAs<TSqlTableRef>(self.ClauseChildren);
    }
};

struct TSqlSelect : TSqlChildren<TSqlSelect, TSqlNode, TClauseSlots<3>, TExprSlots<2>> {
    static constexpr TSqlNodeId NodeId{"Select"};

    ESetQuantifier Quantifier = ESetQuantifier::All;

    auto SelectList(this auto& self) {
        return SlotAs<TSqlSelectList>(self.ClauseChildren[0]);
    }

    auto From(this auto& self) {
        return SlotAs<TSqlFrom>(self.ClauseChildren[1]);
    }

    auto GroupBy(this auto& self) {
        return SlotAs<TSqlGroupBy>(self.ClauseChildren[2]);
    }

    auto& Where(this auto& self) {
        return self.ExprChildren[0];
    }

    auto& Having(this auto& self) {
        return self.ExprChildren[1];
    }
};

struct TSqlSetOp : TSqlChildren<TSqlSetOp, TSqlNode, TClauseSlots<2>, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"SetOp"};

    enum class EOp {
        Union,
        Intersect,
        Except
    };
    EOp Op;

    ESetQuantifier Quantifier;

    auto Left(this auto& self) {
        return SlotAs<TSqlNode>(self.ClauseChildren[0]);
    }

    auto Right(this auto& self) {
        return SlotAs<TSqlNode>(self.ClauseChildren[1]);
    }

    explicit TSqlSetOp(TSqlNodePtr left, TSqlNodePtr right, EOp op, ESetQuantifier quantifier)
        : Op(op)
        , Quantifier(quantifier)
    {
        Left() = std::move(left);
        Right() = std::move(right);
    }
};

struct TSqlExternalModule : TSqlChildren<TSqlExternalModule, TSqlNode, TClauseSlots<0>, TExprSlots<0>> {
    static constexpr TSqlNodeId NodeId{"ExtMod"};

    std::string Name;
    std::string Language;
    std::string Code;
    bool Replace = false;

    explicit TSqlExternalModule(std::string name, std::string language, std::string code, bool replace)
        : Name(std::move(name))
        , Language(std::move(language))
        , Code(std::move(code))
        , Replace(replace)
    { }
};

struct TSqlExternalFunction : TSqlChildren<TSqlExternalFunction, TSqlNode, TClauseSlots<0>, TExprSlots<1>> {
    /*
    argnames -> optional
    CREATE [OR REPLACE] FUNCTION orbit_position(
        [a] DOUBLE,
        [e] DOUBLE,
        [i] DOUBLE,
        [w] DOUBLE,
        [node] DOUBLE,
        [m] DOUBLE,
        [epoch] DOUBLE,
        [t] DOUBLE
    )
    RETURNS (DOUBLE, DOUBLE, DOUBLE) // RETURNS DOUBLE also possible for single return value
    // MODULE is required for external functions:
    SET MODULE TO orbital // SET MODULE = orbital also possible
    // SYMBOL is optional and defaults to the SQL function name:
    [ SET SYMBOL TO orbit_position ] // SET SYMBOL = orbit_position also possible
    ;
    */
    static constexpr TSqlNodeId NodeId{"ExtFunc"};

    std::string ModuleName;

    // CALLED ON NULL INPUT -> false (true unsupported for now)
    // RETURNS NULL ON NULL INPUT -> true (false unsupported for now)

    // external function declaration
    // Name -> Func()->Name
    // Symbol -> Func()->MangledName
    // Args -> Func()->Params
    // RetType -> Func()->RetType
    auto Func(this auto& self) {
        return SlotAs<NQumir::NAst::TFunDecl>(self.ExprChildren[0]);
    }

    bool Replace = false;

    explicit TSqlExternalFunction(bool replace)
        : Replace(replace)
    { }
};

// TMaybeNode tells nodes apart by NodeId alone, so no two nodes may share one.
static_assert([] {
    const std::array ids{
        TSqlCte::NodeId,
        TSqlWithClause::NodeId,
        TSqlOrderItem::NodeId,
        TSqlOrder::NodeId,
        TSqlSelectItem::NodeId,
        TSqlTableName::NodeId,
        TSqlSubqueryTable::NodeId,
        TIdentList::NodeId,
        TJoinCondition::NodeId,
        TSqlJoin::NodeId,
        TSqlQuery::NodeId,
        TSqlSelectList::NodeId,
        TSqlFrameBound::NodeId,
        TSqlWindowFrame::NodeId,
        TSqlWindowSpec::NodeId,
        TSqlRollUp::NodeId,
        TSqlCube::NodeId,
        TSqlGroupingExprOrList::NodeId,
        TSqlGroupingSet::NodeId,
        TSqlGroupBy::NodeId,
        TSqlFrom::NodeId,
        TSqlSelect::NodeId,
        TSqlSetOp::NodeId,
        TSqlExternalModule::NodeId,
        TSqlExternalFunction::NodeId,
    };
    for (size_t i = 0; i < ids.size(); ++i) {
        for (size_t j = i + 1; j < ids.size(); ++j) {
            if (ids[i] == ids[j]) {
                return false;
            }
        }
    }
    return true;
}());

// A subquery used inside an expression. Bridges a SQL query into the Qumir
// expression tree.
struct TSubqueryExpr : NQumir::NAst::TExpr {
    static constexpr NQumir::NAst::TExprNodeId NodeId{"Subquery"};

    enum class EKind {
        Scalar, // ( <select> )
        Exists, // EXISTS ( <select> )
        In,     // <operand> IN ( <select> )
    };

    EKind Form = EKind::Scalar;
    TSqlPtr<TSqlQuery> Query;
    NQumir::NAst::TExprPtr Operand; // left-hand side, used by the IN form

    TSubqueryExpr(NQumir::TLocation loc, EKind kind, TSqlPtr<TSqlQuery> query)
        : NQumir::NAst::TExpr(std::move(loc), NodeId)
        , Form(kind)
        , Query(std::move(query))
    { }

    std::span<const NQumir::NAst::TExprPtr> Children() const override {
        return { &Operand, Operand ? 1u : 0u };
    }

    std::span<NQumir::NAst::TExprPtr> MutableChildren() override {
        return { &Operand, Operand ? 1u : 0u };
    }
};

} // namespace NSql
} // namespace NQdb
