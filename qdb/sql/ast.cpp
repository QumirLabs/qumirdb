#include "ast.h"

namespace NQdb {
namespace NSql {

namespace {

void AddClause(std::vector<TSqlChild>& out, const TSqlNodePtr& node)
{
    if (node) {
        out.push_back({.Clause = node.get()});
    }
}

void AddExpr(std::vector<TSqlChild>& out, const NQumir::NAst::TExprPtr& node)
{
    if (node) {
        out.push_back({.Expr = node.Get()});
    }
}

} // namespace

void TSqlQuery::Children(std::vector<TSqlChild>& out) const
{
    if (WithClause) {
        for (const auto& cte : WithClause->Ctes) {
            AddClause(out, cte->Query);
        }
    }
    AddClause(out, Body);
    if (OrderBy) {
        for (const auto& orderItem : OrderBy->Items) {
            AddExpr(out, orderItem->Expr);
        }
    }
    AddExpr(out, Limit);
    AddExpr(out, Offset);
}

void TSqlSelect::Children(std::vector<TSqlChild>& out) const
{
    if (SelectList) {
        for (const auto& selectItem : SelectList->Items) {
            AddExpr(out, selectItem->Expr);
        }
    }
    if (From) {
        for (const auto& table : From->Items) {
            AddClause(out, table);
        }
    }
    AddExpr(out, Where);
    if (GroupBy) {
        for (const auto& grouping : GroupBy->Items) {
            AddClause(out, grouping);
        }
    }
    AddExpr(out, Having);
}

void TSqlSetOp::Children(std::vector<TSqlChild>& out) const
{
    AddClause(out, Left);
    AddClause(out, Right);
}

void TSqlJoin::Children(std::vector<TSqlChild>& out) const
{
    AddClause(out, Left);
    AddClause(out, Right);
    if (Condition) {
        AddExpr(out, Condition->On);
    }
}

void TSqlSubqueryTable::Children(std::vector<TSqlChild>& out) const
{
    AddClause(out, Query);
}

void TSqlGroupingSet::Children(std::vector<TSqlChild>& out) const
{
    for (const auto& grouping : Items) {
        AddClause(out, grouping);
    }
}

void TSqlRollUp::Children(std::vector<TSqlChild>& out) const
{
    AddExpr(out, Exprs);
}

void TSqlCube::Children(std::vector<TSqlChild>& out) const
{
    AddExpr(out, Exprs);
}

void TSqlGroupingExprOrList::Children(std::vector<TSqlChild>& out) const
{
    AddExpr(out, Exprs);
}

namespace {

bool HasOffset(TSqlFrameBound::EType type) {
    return type == TSqlFrameBound::EType::Preceding || type == TSqlFrameBound::EType::Following;
}

} // namespace

TWindowExpr::TWindowExpr(NQumir::NAst::TExprPtr expr, const TSqlWindowSpec& spec)
    : NQumir::NAst::TExpr(expr->Location, NodeId)
{
    Operands.push_back(std::move(expr));
    if (spec.PartitionBy) {
        HasPartitionBy = true;
        Operands.push_back(spec.PartitionBy);
    }
    if (spec.OrderBy) {
        for (const auto& item : spec.OrderBy->Items) {
            Order.push_back({.Desc = item->Desc, .NullOrder = item->NullOrder});
            Operands.push_back(item->Expr);
        }
    }
    FrameType = spec.Frame->Type;
    FrameStart = spec.Frame->Start->Type;
    if (HasOffset(FrameStart)) {
        Operands.push_back(spec.Frame->Start->Expr);
    }
    if (spec.Frame->End) {
        FrameEnd = spec.Frame->End->Type;
        if (HasOffset(*FrameEnd)) {
            Operands.push_back(spec.Frame->End->Expr);
        }
    }
}

NQumir::NAst::TExprPtr TWindowExpr::FrameStartOffset() const {
    return HasOffset(FrameStart) ? Operands[1 + HasPartitionBy + Order.size()] : nullptr;
}

NQumir::NAst::TExprPtr TWindowExpr::FrameEndOffset() const {
    return FrameEnd && HasOffset(*FrameEnd) ? Operands.back() : nullptr;
}

} // namespace NSql
} // namespace NQdb
