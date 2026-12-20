#include <gtest/gtest.h>
#include "mock_source.h"
#include "sql_plan.h"

#include <qdb/plan/ops/hop.h>

#include <map>
#include <string>

using namespace NQdb;

namespace {

const THopOperator* FindHop(const IOperator* op) {
    if (auto* hop = dynamic_cast<const THopOperator*>(op)) {
        return hop;
    }
    for (const auto& child : op->Inputs()) {
        if (auto* found = FindHop(child.Get())) {
            return found;
        }
    }
    return nullptr;
}

std::string BuildError(const std::string& sql, std::map<std::string, ITable*>& tables) {
    auto plan = TryBuildSqlPlan(sql, tables);
    return plan ? "" : plan.error().ToString();
}

} // namespace

TEST(HopPlan, Structure) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = TryBuildSqlPlan("SELECT x FROM HOP(t, ts, 5, 10, 2) AS h", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    auto* hop = FindHop(plan->Get());
    ASSERT_NE(hop, nullptr);
    EXPECT_EQ(hop->Slide(), 5u);
    EXPECT_EQ(hop->Size(), 10u);
    EXPECT_EQ(hop->Offset(), std::optional<uint64_t>(2));
    ASSERT_EQ(hop->OutputColumns()->Fields.size(), 4u);
    EXPECT_EQ(hop->OutputColumns()->Fields[2].first, THopOperator::WindowStartColumn);
    EXPECT_EQ(hop->OutputColumns()->Fields[3].first, THopOperator::WindowEndColumn);
}

TEST(HopPlan, OverSubquery) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = TryBuildSqlPlan("SELECT x FROM HOP((SELECT ts, x FROM t), ts, 5, 10)", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
    EXPECT_NE(FindHop(plan->Get()), nullptr);
}

TEST(HopPlan, TableNamedHop) {
    NQdb::TMockSource hop({"x"});
    std::map<std::string, ITable*> tables = {{"hop", &hop}};

    auto plan = TryBuildSqlPlan("SELECT x FROM hop", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
    EXPECT_EQ(FindHop(plan->Get()), nullptr);
}

TEST(HopPlan, Errors) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    EXPECT_NE(BuildError("SELECT x FROM HOP(t, nope, 5, 10)", tables).find("not found"), std::string::npos);
    EXPECT_NE(BuildError("SELECT x FROM HOP(t, ts, 0, 10)", tables).find("slide must be positive"), std::string::npos);
    EXPECT_NE(BuildError("SELECT x FROM HOP(t, ts, 10, 5)", tables).find("not be less than the slide"), std::string::npos);
    EXPECT_NE(BuildError("SELECT x FROM HOP(t, ts, 5, 10, 5)", tables).find("offset must be less"), std::string::npos);
    EXPECT_NE(BuildError("SELECT x FROM HOP(t, ts, 1, 5000)", tables).find("more than"), std::string::npos);
}

TEST(HopPlan, HopOnBothSidesOfJoinIsRejected) {
    NQdb::TMockSource t({"ts", "x"});
    NQdb::TMockSource u({"ts", "y"});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"u", &u}};

    EXPECT_NE(BuildError(
        "SELECT a.x FROM HOP(t, ts, 5, 10) a JOIN HOP(u, ts, 5, 10) b ON a.x = b.y", tables)
        .find("both sides"), std::string::npos);

    auto plan = TryBuildSqlPlan(
        "SELECT a.x FROM HOP(t, ts, 5, 10) a JOIN u ON a.x = u.y", tables);
    EXPECT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
