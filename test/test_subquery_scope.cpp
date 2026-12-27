#include <gtest/gtest.h>
#include "mock_source.h"
#include "test_types.h"

#include <qdb/plan/build.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/const_fold.h>
#include <qdb/sql/parser.h>

#include <expected>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>

using namespace NQdb;

namespace {

// Plans `sql` over `t (x, y)` and `opaque`, a source whose columns the planner
// cannot list before building it. Returns the planning error, if any.
std::string PlanningError(std::string_view sql) {
    TMockSource t({"x", "y"});
    std::istringstream in{std::string(sql)};
    NSql::TTokenStream ts(in);
    NSql::TParser parser(TestTypes(), DefaultMaxNesting);
    auto parsed = parser.Parse(ts);
    if (!parsed) {
        return parsed.error().ToString();
    }
    const auto annotation = TestAnnotation();
    TConstFolder folder(TestTypes(), annotation);
    auto plan = BuildPlan(TestTypes(), annotation, folder, parsed.value(), [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        if (table == "t") {
            return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(t), std::string(table));
        }
        if (table == "opaque") {
            return NQumir::MakeIntrusive<TCteRef>(types, std::make_shared<TCteDefinition>());
        }
        return std::unexpected(NQumir::TError("unknown table: " + std::string(table)));
    });
    return plan
        ? std::string()
        : plan.error().ToString();
}

} // namespace

// Classification needs every column of a FROM item. A source that cannot list them
// is an error: taken as columnless, its bare names would look outer and could be
// mistaken for correlations.
TEST(SubqueryScope, RejectsSourceWithUnresolvedColumns) {
    for (const auto sql : {
        "SELECT x FROM t WHERE x < (SELECT max(k) FROM opaque WHERE k > 0)",
        "SELECT x FROM t WHERE x IN (SELECT k FROM opaque WHERE k > 0) OR y = 0",
    }) {
        EXPECT_NE(
            PlanningError(sql).find("subquery source 'opaque' has unresolved columns"),
            std::string::npos)
            << sql;
    }
}

TEST(SubqueryScope, ReportsUnknownTable) {
    for (const auto sql : {
        "SELECT x FROM t WHERE x < (SELECT max(k) FROM missing WHERE k > 0)",
        "SELECT x FROM t WHERE x < (SELECT max(k) FROM (SELECT * FROM missing) d WHERE k > 0)",
    }) {
        EXPECT_NE(PlanningError(sql).find("unknown table: missing"), std::string::npos) << sql;
    }
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
