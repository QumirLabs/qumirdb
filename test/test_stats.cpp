#include <gtest/gtest.h>
#include "mock_source.h"
#include "test_types.h"
#include "test_util.h"

#include <qdb/io/parquet/source.h>
#include <qdb/exec/planner_helpers.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/stats.h>
#include <qdb/plan/ops/union.h>
#include <qdb/plan/pipeline.h>
#include <qdb/plan/passes/cbo/dpccp.h>
#include <qdb/plan/passes/const_eval.h>
#include <qdb/plan/passes/estimate_stats.h>
#include <qdb/plan/passes/qualify_columns.h>
#include <qdb/plan/passes/row_group_predicate.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>
#include <qdb/scheduler/settings/settings.h>

#include <qumir/parser/core/printer.h>
#include <qumir/parser/type.h>

#include <bit>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <parquet/arrow/writer.h>

using NQdb::TStats;
using NQdb::WriteParquet;
using TColumnStats = NQdb::TStats::TColumnStats;

namespace {

// The estimates of `plan`, with a evaluator of their own, as one query has.
NQdb::TStatsPtr Estimate(NQdb::TOperatorPtr plan) {
    NQdb::TConstEvaluator evaluator(NQdb::TestTypes(), NQdb::TestAnnotation());
    return NQdb::EstimateStats(std::move(plan), evaluator);
}

// The domain and the distinct values of a column in the rows of `op`.
std::pair<uint64_t, uint64_t> Counts(const NQdb::TOperatorPtr& op, const std::string& column) {
    const auto& stats = *op->Stats_->ColumnStats.at(column);
    return {stats.Domain.value(), stats.Distinct.value()};
}

// Build a histogram (raw uint64 bit patterns) from typed boundary values.
template<typename T>
std::vector<uint64_t> Hist(std::initializer_list<T> values) {
    std::vector<uint64_t> out;
    out.reserve(values.size());
    for (T v : values) {
        out.push_back(std::bit_cast<uint64_t>(v));
    }
    return out;
}

} // namespace

// --- TColumnStats scalar accessors: bit_cast round-trip ----------------------

TEST(StatsTest, MinMaxRoundTrip) {
    TColumnStats cs;
    cs.MinValue = std::bit_cast<uint64_t>(int64_t{-7});
    cs.MaxValue = std::bit_cast<uint64_t>(int64_t{42});
    EXPECT_EQ(cs.GetMinValue<int64_t>().value(), -7);
    EXPECT_EQ(cs.GetMaxValue<int64_t>().value(), 42);

    TColumnStats fd;
    fd.MinValue = std::bit_cast<uint64_t>(double{0.5});
    fd.MaxValue = std::bit_cast<uint64_t>(double{3.5});
    EXPECT_DOUBLE_EQ(fd.GetMinValue<double>().value(), 0.5);
    EXPECT_DOUBLE_EQ(fd.GetMaxValue<double>().value(), 3.5);

    TColumnStats empty;
    EXPECT_FALSE(empty.GetMinValue<int64_t>().has_value());
}

// --- FractionBelow: equi-depth histogram selectivity -------------------------

TEST(StatsTest, FractionBelowUniformInt) {
    // 100 buckets over [0, 1000): boundaries 0,10,...,1000.
    TColumnStats cs;
    std::vector<uint64_t> h;
    for (int64_t v = 0; v <= 1000; v += 10) h.push_back(std::bit_cast<uint64_t>(v));
    cs.Histogram = std::move(h);

    EXPECT_DOUBLE_EQ(cs.FractionBelow<int64_t>(-1).value(), 0.0);   // below min
    EXPECT_DOUBLE_EQ(cs.FractionBelow<int64_t>(1000).value(), 1.0); // at/above max
    EXPECT_DOUBLE_EQ(cs.FractionBelow<int64_t>(500).value(), 0.5);  // boundary
    EXPECT_DOUBLE_EQ(cs.FractionBelow<int64_t>(250).value(), 0.25);
    EXPECT_NEAR(cs.FractionBelow<int64_t>(505).value(), 0.505, 1e-9); // mid-bucket interp
}

TEST(StatsTest, FractionBelowDouble) {
    TColumnStats cs;
    cs.Histogram = Hist<double>({0.0, 0.5, 1.0}); // 2 buckets
    EXPECT_DOUBLE_EQ(cs.FractionBelow<double>(0.5).value(), 0.5);
    EXPECT_DOUBLE_EQ(cs.FractionBelow<double>(0.25).value(), 0.25);
    EXPECT_DOUBLE_EQ(cs.FractionBelow<double>(-1.0).value(), 0.0);
    EXPECT_DOUBLE_EQ(cs.FractionBelow<double>(2.0).value(), 1.0);
}

TEST(StatsTest, FractionBelowRepeatedBoundaries) {
    // Heavy low value: several buckets collapse at 0 (low-cardinality column).
    TColumnStats cs;
    cs.Histogram = Hist<int64_t>({0, 0, 0, 10, 20}); // 4 buckets
    // No divide-by-zero on the repeated [0,0] buckets; monotone result.
    const double at0 = cs.FractionBelow<int64_t>(0).value();
    const double at5 = cs.FractionBelow<int64_t>(5).value();
    const double at15 = cs.FractionBelow<int64_t>(15).value();
    EXPECT_GE(at0, 0.0);
    EXPECT_LE(at0, at5);
    EXPECT_LE(at5, at15);
    EXPECT_LE(at15, 1.0);
}

TEST(StatsTest, FractionBelowAcceptsAnyBound) {
    TColumnStats cs;
    cs.Histogram = Hist<double>({0.0, 0.5, 1.0});
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    EXPECT_FALSE(cs.FractionBelow(nan).has_value());
    EXPECT_FALSE(cs.FractionBelow(nan, true).has_value());
    EXPECT_DOUBLE_EQ(cs.FractionBelow(inf, true).value(), 1.0);
    EXPECT_DOUBLE_EQ(cs.FractionBelow(-inf).value(), 0.0);

    // The width of this bucket does not fit in int64.
    TColumnStats wide;
    wide.Histogram = Hist<int64_t>({std::numeric_limits<int64_t>::min(), 0,
        std::numeric_limits<int64_t>::max()});
    EXPECT_DOUBLE_EQ(wide.FractionBelow<int64_t>(0, true).value(), 0.5);
    // Nor does the width of this one in a double.
    const double max = std::numeric_limits<double>::max();
    cs.Histogram = Hist<double>({-max, max});
    EXPECT_DOUBLE_EQ(cs.FractionBelow(max / 2).value(), 0.5);
    EXPECT_DOUBLE_EQ(cs.FractionBelow(-max / 2).value(), 0.5);
}

TEST(StatsTest, FractionBelowEmptyHistogram) {
    TColumnStats cs;
    EXPECT_FALSE(cs.FractionBelow<int64_t>(5).has_value());
}

TEST(StatsTest, FractionBelowStrictExcludesTheValue) {
    // The value 5 holds half of the rows, so it repeats as a boundary.
    TColumnStats cs;
    cs.Histogram = Hist<int64_t>({0, 5, 5, 5, 10}); // 4 buckets
    EXPECT_DOUBLE_EQ(cs.FractionBelow<int64_t>(5).value(), 0.75);       // <= 5
    EXPECT_DOUBLE_EQ(cs.FractionBelow<int64_t>(5, true).value(), 0.25); // < 5
    // Between heavy values there is nothing to exclude.
    EXPECT_DOUBLE_EQ(cs.FractionBelow<int64_t>(7, true).value(),
        cs.FractionBelow<int64_t>(7).value());
    EXPECT_DOUBLE_EQ(cs.FractionBelow<int64_t>(0, true).value(), 0.0);  // nothing below min
    EXPECT_DOUBLE_EQ(cs.FractionBelow<int64_t>(11, true).value(), 1.0);

    // A heavy maximum is not below itself.
    TColumnStats top;
    top.Histogram = Hist<int64_t>({0, 5, 10, 10, 10});
    EXPECT_DOUBLE_EQ(top.FractionBelow<int64_t>(10).value(), 1.0);
    EXPECT_DOUBLE_EQ(top.FractionBelow<int64_t>(10, true).value(), 0.5);
}

// --- TParquetFile::Stats(): row count + standard column stats --------------

TEST(StatsTest, ParquetStandardStats) {
    const std::string path = "/tmp/test_stats_qdb.parquet";

    arrow::Int64Builder id;
    arrow::DoubleBuilder val;
    arrow::StringBuilder name;
    (void)id.AppendValues({1, 2, 3, 4});
    (void)val.AppendValues({1.5, 2.5, 3.5, 0.5});
    (void)name.Append("a");
    (void)name.Append("b");
    (void)name.AppendNull();
    (void)name.Append("d");

    auto schema = arrow::schema({
        arrow::field("id", arrow::int64(), /*nullable*/ false),
        arrow::field("val", arrow::float64(), false),
        arrow::field("name", arrow::utf8(), /*nullable*/ true),
    });
    auto batch = arrow::RecordBatch::Make(schema, 4, {
        id.Finish().ValueOrDie(),
        val.Finish().ValueOrDie(),
        name.Finish().ValueOrDie(),
    });
    WriteParquet(path, batch);

    NQdb::TParquetFile source(path);
    auto st = source.Stats();
    ASSERT_TRUE(st != nullptr);          // always present: parquet carries num_rows
    EXPECT_EQ(st->RowCount, 4u);

    const auto& idStats = st->ColumnStats.at("id");
    EXPECT_EQ(idStats->GetMinValue<int64_t>().value(), 1);
    EXPECT_EQ(idStats->GetMaxValue<int64_t>().value(), 4);
    EXPECT_EQ(idStats->NullCount.value(), 0u);

    const auto& valStats = st->ColumnStats.at("val");
    EXPECT_DOUBLE_EQ(valStats->GetMinValue<double>().value(), 0.5);
    EXPECT_DOUBLE_EQ(valStats->GetMaxValue<double>().value(), 3.5);

    const auto& nameStats = st->ColumnStats.at("name");
    EXPECT_EQ(nameStats->NullCount.value(), 1u);   // one null aggregated
    EXPECT_FALSE(nameStats->MinValue.has_value());  // string: no numeric min/max
}

TEST(StatsTest, ParquetRowGroupPredicateUsesPerGroupBounds) {
    const std::string path = "/tmp/test_stats_qdb_row_groups.parquet";
    arrow::Int64Builder x;
    (void)x.AppendValues({0, 1, 100, 101, 0, 1});
    auto schema = arrow::schema({
        arrow::field("x", arrow::int64(), /*nullable*/ false),
    });
    auto batch = arrow::RecordBatch::Make(
        schema, 6, {x.Finish().ValueOrDie()});
    WriteParquet(path, batch, /*rowGroupRows*/ 2);

    NQdb::TParquetFile source(path);
    ASSERT_EQ(source.ScanRowGroups().size(), 3u);
    NQdb::TOperatorPtr sourceOp =
        NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(source), path);

    auto filter = NQdb::MakeFilter(NQdb::TestTypes(), sourceOp, "(> x 50)");
    ASSERT_TRUE(filter.has_value()) << filter.error().ToString();
    NQdb::AnnotateTypes(NQdb::TestTypes(), *filter, NQdb::TestAnnotation());
    auto typedFilter = NQdb::TMaybeOp<NQdb::TFilterOperator>(*filter).Cast();
    const auto annotation = NQdb::TestAnnotation();
    auto kept = source.PruneRowGroups(NQdb::TestTypes(), typedFilter->Predicate(), "", annotation);
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_EQ(kept[0].RowGroup, 1u);

    auto sparse = NQdb::MakeFilter(NQdb::TestTypes(), sourceOp, "(< x 10)");
    ASSERT_TRUE(sparse.has_value()) << sparse.error().ToString();
    NQdb::AnnotateTypes(NQdb::TestTypes(), *sparse, NQdb::TestAnnotation());
    auto sparseFilter = NQdb::TMaybeOp<NQdb::TFilterOperator>(*sparse).Cast();
    auto sparseGroups = source.PruneRowGroups(NQdb::TestTypes(), sparseFilter->Predicate(), "", annotation);
    ASSERT_EQ(sparseGroups.size(), 2u);
    EXPECT_EQ(sparseGroups[0].RowGroup, 0u);
    EXPECT_EQ(sparseGroups[1].RowGroup, 2u);

    auto impossible = NQdb::MakeFilter(NQdb::TestTypes(), sourceOp, "(> x 200)");
    ASSERT_TRUE(impossible.has_value()) << impossible.error().ToString();
    NQdb::AnnotateTypes(NQdb::TestTypes(), *impossible, NQdb::TestAnnotation());
    auto impossibleFilter =
        NQdb::TMaybeOp<NQdb::TFilterOperator>(*impossible).Cast();
    EXPECT_TRUE(source.PruneRowGroups(
        NQdb::TestTypes(), impossibleFilter->Predicate(), "", annotation).empty());

    auto emptySource = source.MakeSource(std::vector<int>{}, std::nullopt);
    NQdb::TRowSet rowSet{};
    EXPECT_FALSE(emptySource->Next(rowSet));
}

// --- EstimateStats: filter selectivity propagation (source -> filter) ---------
// NOTE: exercises the whole stats-propagation pipeline. Expected to go green
// once EstimateStats actually computes per-node stats (calls ComputeStatsFor),
// the source's per-column stats are keyed by the qualified name the plan uses,
// and range predicates dispatch FractionBelow on the column's real type.

namespace {

// Source with known column statistics (bare column names, like TParquetFile).
// Each column is i64 with a uniform histogram over [0,1000); ndv is per-column.
struct TStatsSource : NQdb::TMockSource {
    NQdb::TStatsPtr Stats_;

    explicit TStatsSource(
        std::vector<std::pair<std::string, uint64_t>> cols = {{"x", 100}},
        uint64_t rowCount = 1000)
        : TMockSource(ColumnNames(cols))
    {
        Stats_ = std::make_shared<TStats>();
        Stats_->RowCount = rowCount;
        for (size_t i = 0; i < cols.size(); ++i) {
            auto cs = std::make_shared<TColumnStats>();
            cs->Domain = cs->Distinct = cols[i].second;
            cs->MinValue = std::bit_cast<uint64_t>(int64_t{0});
            cs->MaxValue = std::bit_cast<uint64_t>(int64_t{999});
            for (int64_t v = 0; v <= 1000; v += 10) {       // uniform, 100 buckets
                cs->Histogram.push_back(std::bit_cast<uint64_t>(v));
            }
            Stats_->ColumnStats[Names[i]] = std::move(cs); // bare name
        }
    }

    const NQdb::TStatsPtr Stats() const override { return Stats_; }

private:
    static std::vector<std::string> ColumnNames(
        const std::vector<std::pair<std::string, uint64_t>>& cols)
    {
        std::vector<std::string> names;
        for (const auto& [name, ndv] : cols) {
            names.push_back(name);
        }
        return names;
    }
};

} // namespace

TEST(StatsTest, FilterSelectivityPropagation) {
    TStatsSource src({{"x", 500}, {"y", 900}});
    // A source tells only the domain.
    src.Stats_->ColumnStats.at("x")->Distinct.reset();
    src.Stats_->ColumnStats.at("y")->Distinct.reset();
    auto sourceOp = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(src), "t");
    NQdb::TOperatorPtr plan = sourceOp;

    auto filter = NQdb::MakeFilter(NQdb::TestTypes(), plan, "(< x 250)");
    ASSERT_TRUE(filter.has_value()) << filter.error().ToString();
    plan = *filter;

    NQdb::ApplyPlanPasses(NQdb::TestTypes(), plan, {.Annotation = NQdb::TestAnnotation()});

    ASSERT_TRUE(plan->Stats_ != nullptr) << "filter got no propagated stats";
    // x < 250 over uniform [0,1000) => ~25% of 1000 rows.
    EXPECT_GE(plan->Stats_->RowCount, 200u);
    EXPECT_LE(plan->Stats_->RowCount, 300u);
    EXPECT_TRUE(sourceOp->RowGroupPredicate());
    EXPECT_TRUE(NQdb::TMaybeOp<NQdb::TFilterOperator>(plan));

    using TCounts = std::pair<uint64_t, uint64_t>;
    EXPECT_EQ(Counts(sourceOp, "t.x"), TCounts(500, 500));
    // The filter keeps a quarter of the set of x, so y has more distinct values than rows.
    EXPECT_EQ(Counts(plan, "t.x"), TCounts(125, 125));
    EXPECT_EQ(Counts(plan, "t.y"), TCounts(900, 900));
    // The groups hold a selection of the values of the set.
    NQdb::TOperatorPtr groups = NQumir::MakeIntrusive<NQdb::TAggregateOperator>(
        NQdb::TestTypes(), plan, std::vector<std::string>{"t.y"}, std::vector<NQdb::TAggregateSpec>{});
    ASSERT_TRUE(Estimate(groups));
    EXPECT_EQ(Counts(groups, "t.y"), TCounts(900, 250));
}

// Three of seven buckets hold the value 0, and the other 1000 values lie in four. So the
// upper half of the range has two sevenths of the rows and half of these values.
TEST(StatsTest, FilterCutsTheSetBesideAHeavyValue) {
    TStatsSource src({{"x", 1001}}, 70000);
    auto& x = *src.Stats_->ColumnStats.at("x");
    x.MinValue = std::bit_cast<uint64_t>(int64_t{0});
    x.MaxValue = std::bit_cast<uint64_t>(int64_t{10000});
    x.Histogram = Hist<int64_t>({0, 0, 0, 0, 2500, 5000, 7500, 10000});
    auto source = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(src), "");
    source->SetAlias(NQdb::TestTypes(), "t");
    auto filter = NQdb::MakeFilter(NQdb::TestTypes(), source, "(> |t.x| 5000)");
    ASSERT_TRUE(filter.has_value()) << filter.error().ToString();
    auto stats = Estimate(*filter);
    ASSERT_TRUE(stats);
    EXPECT_NEAR(static_cast<double>(stats->RowCount), 20000.0, 10.0);
    EXPECT_EQ(Counts(*filter, "t.x"), (std::pair<uint64_t, uint64_t>(500, 500)));
}

namespace {

// A UNION ALL of the rows of `a` and `b` that pass their filters.
NQdb::TOperatorPtr MakeUnion(TStatsSource& a, const char* filterA, TStatsSource& b, const char* filterB) {
    std::vector<NQdb::TOperatorPtr> branches;
    for (const auto& [source, alias, predicate] : {std::tuple{&a, "a", filterA}, std::tuple{&b, "b", filterB}}) {
        auto scan = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(*source), "");
        scan->SetAlias(NQdb::TestTypes(), alias);
        auto filter = NQdb::MakeFilter(NQdb::TestTypes(), scan, predicate);
        EXPECT_TRUE(filter.has_value()) << filter.error().ToString();
        branches.push_back(*filter);
    }
    return NQumir::MakeIntrusive<NQdb::TUnionAllOperator>(NQdb::TestTypes(), branches);
}

} // namespace

// Branches that read one column have one set, and the sets of two tables add up, as far as
// integers fit between their ends. The origin has the set without the conditions, also when
// the branches hold the two halves of it, as in the last case. The rows stay where the
// branches have them: an archive and the current table of the fourth case have half of
// theirs in the last fifth of the range.
TEST(StatsTest, UnionUnitesTheSetsOfItsBranches) {
    TStatsSource table({{"x", 500}, {"y", 1000}}, 1000);
    TStatsSource other({{"x", 500}, {"y", 1000}}, 1000);
    TStatsSource nullable({{"x", 500}, {"y", 1000}}, 1000);
    nullable.Cols[0].Type = NQdb::MakeNullableType(NQdb::TestTypes(), nullable.Cols[0].Type);
    TStatsSource full({{"x", 1000}, {"y", 1000}}, 1000);
    TStatsSource copy({{"x", 1000}, {"y", 1000}}, 1000);
    struct TCase {
        TStatsSource* A;
        const char* FilterA;
        TStatsSource* B;
        const char* FilterB;
        uint64_t Domain;
        uint64_t Whole;
        double Last; // The part of the rows in the last tenth of the range.
    };
    const std::vector<TCase> cases = {
        {&table, "(>= |a.y| 0)", &table, "(== |b.y| 7)", 500, 500, 0.1},
        {&table, "(>= |a.y| 0)", &other, "(== |b.y| 7)", 501, 501, 0.1},
        {&table, "(< |a.x| 400)", &other, "(< |b.x| 400)", 400, 1000, 0.0},
        {&table, "(< |a.x| 200)", &other, "(>= |b.x| 800)", 200, 1000, 0.25},
        {&table, "(< |a.x| 400)", &nullable, "(< |b.x| 400)", 400, 1000, 0.0},
        {&full, "(< |a.x| 500)", &copy, "(>= |b.x| 500)", 1000, 1000, 0.1},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(std::string(c.FilterA) + " " + c.FilterB);
        auto all = MakeUnion(*c.A, c.FilterA, *c.B, c.FilterB);
        NQdb::ApplyPlanPasses(NQdb::TestTypes(), all, {.Annotation = NQdb::TestAnnotation()});
        ASSERT_TRUE(all->Stats_ != nullptr);
        const auto& x = *all->Stats_->ColumnStats.at("a.x");
        EXPECT_EQ(x.Domain, c.Domain);
        EXPECT_EQ(x.Origins.front()->Distinct, c.Whole);
        const auto last = NQdb::MakeFilter(NQdb::TestTypes(), all, "(>= |a.x| 900)");
        ASSERT_TRUE(last.has_value()) << last.error().ToString();
        EXPECT_NEAR(Estimate(*last)->RowCount, c.Last * all->Stats_->RowCount, 0.01 * all->Stats_->RowCount);
    }
}

// The groups of a union are not bounded by a key that lacks statistics in one branch:
// 10 * 300 of the first branch and 10 times the default of 100 of the second.
TEST(StatsTest, UnknownKeyDoesNotBoundTheGroupsOfAUnion) {
    TStatsSource known({{"x", 10}, {"y", 300}}, 10000);
    TStatsSource unknown({{"x", 10}, {"y", 300}}, 10000);
    unknown.Stats_->ColumnStats.erase("y");
    NQdb::TOperatorPtr plan = NQumir::MakeIntrusive<NQdb::TAggregateOperator>(
        NQdb::TestTypes(), MakeUnion(known, "(>= |a.x| 0)", unknown, "(>= |b.x| 0)"),
        std::vector<std::string>{"a.x", "a.y"}, std::vector<NQdb::TAggregateSpec>{});
    NQdb::ApplyPlanPasses(NQdb::TestTypes(), plan, {.Annotation = NQdb::TestAnnotation()});
    ASSERT_TRUE(plan->Stats_ != nullptr);
    EXPECT_EQ(plan->Stats_->RowCount, 4000u);
}

// A cast that only makes a column nullable changes no value, one to another type can.
TEST(StatsTest, CastToNullableKeepsTheStatistics) {
    auto& types = NQdb::TestTypes();
    const auto integer = types.MakeInteger();
    const auto money = NQdb::MakeDecimalType(types, {9, 2});
    const auto text = NQumir::NRegistry::QumirDbNamedType(types, "StringView");
    struct TCase {
        NQumir::NAst::TTypePtr From;
        NQumir::NAst::TTypePtr To;
        bool Kept;
    };
    const std::vector<TCase> cases = {
        {integer, integer, true},
        {money, money, true},
        {money, NQdb::MakeDecimalType(types, {9, 4}), false},
        {text, text, true},
        {text, NQumir::NRegistry::QumirDbNamedType(types, "DictString"), false},
    };
    for (size_t i = 0; i < cases.size(); ++i) {
        SCOPED_TRACE(i);
        TStatsSource src;
        src.Cols[0].Type = cases[i].From;
        auto scan = NQumir::MakeIntrusive<NQdb::TSourceOperator>(types, Borrow(src), "");
        scan->SetAlias(types, "t");
        auto cast = NQumir::MakeIntrusive<NQumir::NAst::TCastExpr>(
            NQumir::TLocation{},
            NQumir::MakeIntrusive<NQumir::NAst::TIdentExpr>(NQumir::TLocation{}, "t.x"),
            NQdb::MakeNullableType(types, cases[i].To));
        NQdb::TOperatorPtr plan = NQumir::MakeIntrusive<NQdb::TProjectOperator>(
            types, scan, std::vector<NQdb::TProjectionSpec>{{.Name = "y", .Expression = cast}});
        ASSERT_TRUE(Estimate(plan));
        EXPECT_EQ(plan->Stats_->ColumnStats.contains("y"), cases[i].Kept);
    }
}

namespace {

// A 1000-row table: x is i64, uniform on [0, 1000); n is Nullable<i64> and
// NULL in 200 rows. SQL-level selectivity cases live in the regression suite
// test/regtest/cases/selectivity; these two need what it cannot set up.
class NullCountStats : public ::testing::Test {
protected:
    NullCountStats() {
        Src.Cols[1].Type = NQdb::MakeNullableType(NQdb::TestTypes(), Src.Cols[1].Type);
        Src.Stats_->ColumnStats.at("n")->NullCount = 200;
    }

    // Row estimate of the filters stacked on the source, innermost first. No
    // pushdown runs, so the filters stay separate.
    uint64_t Rows(std::initializer_list<const char*> predicates) {
        NQdb::TOperatorPtr plan = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(Src), "t");
        for (const char* predicate : predicates) {
            auto filter = NQdb::MakeFilter(NQdb::TestTypes(), plan, predicate);
            EXPECT_TRUE(filter.has_value()) << filter.error().ToString();
            plan = *filter;
        }
        NQdb::AssignSourceAliases(NQdb::TestTypes(), plan);
        NQdb::QualifyColumns(NQdb::TestTypes(), plan);
        NQdb::AnnotateTypes(NQdb::TestTypes(), plan, NQdb::TestAnnotation());
        return Estimate(plan)->RowCount;
    }

    TStatsSource Src{{{"x", 100}, {"n", 100}}, 1000};
};

} // namespace

// A Parquet file always records null counts, so a suite fixture has them.
TEST_F(NullCountStats, IsNullWithoutNullCountKeepsDefaultSelectivity) {
    Src.Stats_->ColumnStats.at("n")->NullCount.reset();
    EXPECT_EQ(Rows({"(call qdb_is_null n)"}), 500u);
    EXPECT_EQ(Rows({"(! (call qdb_is_null n))"}), 500u);
}

// The pipeline pushes a single-table filter down to the scan, so SQL does not
// leave an IS NULL filter above another operator with a null count.
TEST_F(NullCountStats, NullCountAppliesOnlyAboveTheSource) {
    // 100 rows reach the outer filter, fewer than the table has nulls: the
    // table-wide count says nothing about them.
    EXPECT_EQ(Rows({"(< x 100)", "(! (call qdb_is_null n))"}), 50u);
}

TEST(StatsTest, AggregateStatsAccountForGroupingSets) {
    TStatsSource src({{"x", 100}, {"y", 100}}, 100);
    auto input = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(src), "");
    input->SetAlias(NQdb::TestTypes(), "t");
    auto aggregate = NQumir::MakeIntrusive<NQdb::TAggregateOperator>(NQdb::TestTypes(),
        input, std::vector<std::string>{"t.x", "t.y"},
        std::vector<NQdb::TAggregateSpec>{});
    aggregate->MutableGroupingSets() = {{0}, {1}};

    auto stats = Estimate(aggregate);

    ASSERT_TRUE(stats);
    EXPECT_EQ(stats->RowCount, 200u);
    EXPECT_DOUBLE_EQ(stats->Cost, input->Stats_->Cost
        + 2.0 * src.Stats_->RowCount * NQdb::EstimateTypeWidth(aggregate->OutputColumns()));
    EXPECT_TRUE(stats->ColumnStats.at("t.x")->Histogram.empty());
    EXPECT_TRUE(stats->ColumnStats.at("t.y")->Histogram.empty());

    // ROLLUP(x, y) reads the input once; (x) and () fold their parents.
    aggregate->MutableGroupingSets() = {{0, 1}, {0}, {}};
    stats = Estimate(aggregate);
    ASSERT_TRUE(stats);
    EXPECT_DOUBLE_EQ(stats->Cost, input->Stats_->Cost
        + (src.Stats_->RowCount + static_cast<double>(stats->RowCount))
            * NQdb::EstimateTypeWidth(aggregate->OutputColumns()));
}

TEST(StatsTest, AggregateInitialCapacityUsesNdvAndPartitionCount) {
    TStatsSource src({{"x", 100}}, 1000);
    auto input = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(src), "t");
    input->Stats_ = src.Stats_;
    NQdb::TAggregateOperator aggregate(NQdb::TestTypes(), input, {"x"}, {});

    // ceil(100 / 0.875) rounds up to the next power of two.
    EXPECT_EQ(NQdb::EstimateAggregateInitialCapacity(aggregate, 1), 128);
    // Four disjoint partition-local tables each expect 25 groups.
    EXPECT_EQ(NQdb::EstimateAggregateInitialCapacity(aggregate, 4), 32);

    // A task's groups round up, so that no task is planned below its share.
    const auto task = NQdb::EstimateAggregateTask(aggregate, 3);
    EXPECT_EQ(task.InitialCapacity, NQdb::EstimateAggregateInitialCapacity(aggregate, 3));
    EXPECT_EQ(task.Groups, 34u);

    // A key without statistics, such as an expression, leaves the group count
    // unknown to the plan decisions, but the tables are sized by a guess of
    // 100 values for it.
    NQdb::TAggregateOperator missingStats(NQdb::TestTypes(), input, {"x", "unknown"}, {});
    EXPECT_FALSE(NQdb::EstimateAggregateGroupCount(missingStats).has_value());
    EXPECT_EQ(NQdb::EstimateAggregateGroupsForSizing(missingStats), 1000u);
    EXPECT_EQ(NQdb::EstimateAggregateInitialCapacity(missingStats, 1), 2048);
    input->Stats_ = nullptr;
    EXPECT_FALSE(NQdb::EstimateAggregateTask(missingStats, 3).Groups.has_value());
    EXPECT_EQ(NQdb::EstimateAggregateInitialCapacity(missingStats, 1), 8);

    // A grouping without aggregates has no state words, so under auto its
    // kernels have no row layout; row still forces one.
    using enum NQdb::NScheduler::EAggregateTableKind;
    NQdb::TAggregateOperator counted(NQdb::TestTypes(), input, {"x"}, {NQdb::TAggregateSpec{.Name = "c", .Func = "count"}});
    EXPECT_FALSE(NQdb::AggregateMayUseRowLayout(Auto, aggregate));
    EXPECT_TRUE(NQdb::AggregateMayUseRowLayout(Row, aggregate));
    EXPECT_FALSE(NQdb::AggregateMayUseRowLayout(Swiss, aggregate));
    EXPECT_TRUE(NQdb::AggregateMayUseRowLayout(Auto, counted));
    EXPECT_FALSE(NQdb::AggregateMayUseRowLayout(Swiss, counted));
    // A global aggregate's one group is seeded by the swiss Init.
    NQdb::TAggregateOperator global(
        NQdb::TestTypes(), input, {}, {NQdb::TAggregateSpec{.Name = "c", .Func = "count"}}, true);
    EXPECT_FALSE(NQdb::AggregateMayUseRowLayout(Row, global));
}

TEST(StatsTest, AggregateGroupCountUsesNdvProductAndRowCountCap) {
    TStatsSource src({{"x", 100}, {"y", 20}}, 1000);
    auto input = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(src), "t");
    input->Stats_ = src.Stats_;

    NQdb::TAggregateOperator product(NQdb::TestTypes(), input, {"x", "y"}, {});
    EXPECT_EQ(NQdb::EstimateAggregateGroupCount(product), 1000);

    NQdb::TAggregateOperator oneKey(NQdb::TestTypes(), input, {"x"}, {});
    EXPECT_EQ(NQdb::EstimateAggregateGroupCount(oneKey), 100);

    NQdb::TAggregateOperator missingStats(NQdb::TestTypes(), input, {"unknown"}, {});
    EXPECT_FALSE(NQdb::EstimateAggregateGroupCount(missingStats).has_value());
}

TEST(StatsTest, ShufflePartitionsFollowEstimatedRows) {
    using NQdb::NScheduler::ChooseShufflePartitionCount;
    NQdb::NScheduler::TSettings settings;
    settings.Scheduler.WorkerCount = 18;

    // Without an estimate, or below the lane count, min(lanes, workers / 2) stays.
    EXPECT_EQ(ChooseShufflePartitionCount(32, std::nullopt, settings), 9u);
    EXPECT_EQ(ChooseShufflePartitionCount(4, std::nullopt, settings), 4u);
    EXPECT_EQ(ChooseShufflePartitionCount(32, 6'000'000, settings), 9u);
    // One partition per 2^20 rows up to the workers, from any number of lanes.
    EXPECT_EQ(ChooseShufflePartitionCount(4, 12'000'000, settings), 12u);
    EXPECT_EQ(ChooseShufflePartitionCount(1, 100'000'000, settings), 18u);

    settings.HashShuffle.MaxPartitionCount = 12;
    EXPECT_EQ(ChooseShufflePartitionCount(32, 100'000'000, settings), 12u);
    settings.HashShuffle.MaxPartitionCount = 4;
    EXPECT_EQ(ChooseShufflePartitionCount(32, std::nullopt, settings), 4u);
    settings.HashShuffle.PartitionCount = 3;
    settings.HashShuffle.MaxPartitionCount = 0;
    EXPECT_EQ(ChooseShufflePartitionCount(32, 100'000'000, settings), 3u);
}

TEST(StatsTest, AggregatePartitionsExpandForLargeFixedWidthCardinality) {
    TStatsSource src({{"x", 100'000'000}}, 100'000'000);
    auto input = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(src), "t");
    input->Stats_ = src.Stats_;
    NQdb::TAggregateOperator aggregate(NQdb::TestTypes(), input, {"x"}, {});

    NQdb::NScheduler::TSettings settings;
    settings.Scheduler.WorkerCount = 18;
    EXPECT_EQ(NQdb::NScheduler::ChooseAggregatePartitionCount(
        aggregate, 32, settings), 18);

    settings.HashShuffle.MaxPartitionCount = 12;
    EXPECT_EQ(NQdb::NScheduler::ChooseAggregatePartitionCount(
        aggregate, 32, settings), 12);
}

TEST(StatsTest, AggregatePartitionsKeepBaseForUncertainOrCheapCases) {
    NQdb::NScheduler::TSettings settings;
    settings.Scheduler.WorkerCount = 18;

    TStatsSource lowGroups({{"x", 1000}}, 100'000'000);
    auto lowInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(lowGroups), "t");
    lowInput->Stats_ = lowGroups.Stats_;
    NQdb::TAggregateOperator lowAggregate(NQdb::TestTypes(), lowInput, {"x"}, {});
    EXPECT_EQ(NQdb::NScheduler::ChooseAggregatePartitionCount(
        lowAggregate, 32, settings), 9);

    TStatsSource filtered({{"x", 30'000'000}}, 30'000'000);
    auto filteredInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(filtered), "t");
    filteredInput->Stats_ = filtered.Stats_;
    NQdb::TAggregateOperator filteredAggregate(NQdb::TestTypes(), filteredInput, {"x"}, {});
    EXPECT_EQ(NQdb::NScheduler::ChooseAggregatePartitionCount(
        filteredAggregate, 32, settings), 9);

    TStatsSource strings({{"x", 100'000'000}}, 100'000'000);
    strings.Cols[0].Type = NQdb::TestTypes().Make<NQumir::NAst::TStringType>();
    auto stringInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(strings), "t");
    stringInput->Stats_ = strings.Stats_;
    NQdb::TAggregateOperator stringAggregate(NQdb::TestTypes(), stringInput, {"x"}, {});
    EXPECT_EQ(NQdb::NScheduler::ChooseAggregatePartitionCount(
        stringAggregate, 32, settings), 9);
}

TEST(StatsTest, ExplicitShufflePartitionsOverrideAggregateHeuristic) {
    TStatsSource src({{"x", 100'000'000}}, 100'000'000);
    auto input = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(src), "t");
    input->Stats_ = src.Stats_;
    NQdb::TAggregateOperator aggregate(NQdb::TestTypes(), input, {"x"}, {});

    NQdb::NScheduler::TSettings settings;
    settings.Scheduler.WorkerCount = 18;
    settings.HashShuffle.PartitionCount = 7;
    settings.HashShuffle.MaxPartitionCount = 7;
    EXPECT_EQ(NQdb::NScheduler::ChooseAggregatePartitionCount(
        aggregate, 4, settings), 7);
}

TEST(StatsTest, PartialAggregateRequiresLargeEstimatedReduction) {
    NQdb::NScheduler::TSettings settings;

    TStatsSource useful({{"x", 10'000'000}}, 100'000'000);
    auto usefulInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(useful), "t");
    usefulInput->Stats_ = useful.Stats_;
    NQdb::TAggregateOperator usefulAggregate(NQdb::TestTypes(), usefulInput, {"x"}, {});
    EXPECT_TRUE(NQdb::NScheduler::ShouldUsePartialAggregate(
        usefulAggregate, settings));

    TStatsSource weak({{"x", 30'000'000}}, 100'000'000);
    auto weakInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(weak), "t");
    weakInput->Stats_ = weak.Stats_;
    NQdb::TAggregateOperator weakAggregate(NQdb::TestTypes(), weakInput, {"x"}, {});
    EXPECT_FALSE(NQdb::NScheduler::ShouldUsePartialAggregate(
        weakAggregate, settings));

    TStatsSource small({{"x", 10}}, 1000);
    auto smallInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(small), "t");
    smallInput->Stats_ = small.Stats_;
    NQdb::TAggregateOperator smallAggregate(NQdb::TestTypes(), smallInput, {"x"}, {});
    EXPECT_FALSE(NQdb::NScheduler::ShouldUsePartialAggregate(
        smallAggregate, settings));

    settings.Aggregate.EnablePartial = false;
    EXPECT_FALSE(NQdb::NScheduler::ShouldUsePartialAggregate(
        usefulAggregate, settings));
}

// A fact joined to a dimension: the keys are two columns of the dimension, whose
// NDVs multiply to far more than its rows.
TEST(StatsTest, PartialAggregateCountsKeysOfOneTableByItsRows) {
    TStatsSource fact({{"k", 1'000'000}}, 100'000'000);
    TStatsSource dimension({{"id", 1'000'000}, {"x", 900'000}, {"y", 900'000}}, 1'000'000);
    auto left = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(fact), "f");
    left->SetAlias(NQdb::TestTypes(), "f");
    auto right = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(dimension), "d");
    right->SetAlias(NQdb::TestTypes(), "d");
    // Above the LEFT JOIN the keys have no NDV; the dimension below has it.
    for (auto type : {NQdb::EJoinType::Inner, NQdb::EJoinType::Left}) {
        auto join = NQumir::MakeIntrusive<NQdb::TJoinOperator>(NQdb::TestTypes(),
            left, right, std::vector<NQdb::TJoinKey>{{.Left = "f.k", .Right = "d.id"}}, type, nullptr);
        NQdb::TAggregateOperator aggregate(NQdb::TestTypes(), join, {"d.x", "d.y"}, {});
        ASSERT_TRUE(Estimate(join));

        EXPECT_EQ(NQdb::EstimateAggregateGroupCount(aggregate), 1'000'000u);
        EXPECT_TRUE(NQdb::NScheduler::ShouldUsePartialAggregate(aggregate, {}));
    }
}

TEST(StatsTest, PartialAggregateWithoutUsableEstimateDecidesAtRunTime) {
    NQdb::NScheduler::TSettings settings;

    // No statistics for the key: the partial aggregate judges its reduction.
    TStatsSource unknown({{"x", 10'000'000}}, 100'000'000);
    auto unknownInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(unknown), "t");
    unknownInput->Stats_ = unknown.Stats_;
    NQdb::TAggregateOperator unknownAggregate(NQdb::TestTypes(), unknownInput, {"y"}, {});
    EXPECT_TRUE(NQdb::NScheduler::ShouldUsePartialAggregate(
        unknownAggregate, settings));

    // The product of two key NDVs reaches the row count: an estimate, so the
    // plan rule decides, and it promises no reduction.
    TStatsSource saturated({{"x", 11'000'000}, {"y", 11'000'000}}, 100'000'000);
    auto saturatedInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(saturated), "t");
    saturatedInput->Stats_ = saturated.Stats_;
    NQdb::TAggregateOperator saturatedAggregate(NQdb::TestTypes(), saturatedInput, {"x", "y"}, {});
    EXPECT_FALSE(NQdb::NScheduler::ShouldUsePartialAggregate(
        saturatedAggregate, settings));

    // One key with as many values as rows is a unique key: nothing to reduce.
    TStatsSource unique({{"x", 100'000'000}}, 100'000'000);
    auto uniqueInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(unique), "t");
    uniqueInput->Stats_ = unique.Stats_;
    NQdb::TAggregateOperator uniqueAggregate(NQdb::TestTypes(), uniqueInput, {"x"}, {});
    EXPECT_FALSE(NQdb::NScheduler::ShouldUsePartialAggregate(
        uniqueAggregate, settings));

    // The groups are at least those of the keys with statistics, whatever the
    // key without them adds, so their estimate rules the partial out on its own.
    TStatsSource wideKey({{"x", 30'000'000}}, 100'000'000);
    auto wideKeyInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(wideKey), "t");
    wideKeyInput->Stats_ = wideKey.Stats_;
    NQdb::TAggregateOperator wideKeyAggregate(NQdb::TestTypes(), wideKeyInput, {"x", "y"}, {});
    EXPECT_FALSE(NQdb::NScheduler::ShouldUsePartialAggregate(
        wideKeyAggregate, settings));
    TStatsSource widePair({{"x", 20'000}, {"y", 20'000}}, 100'000'000);
    auto widePairInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(widePair), "t");
    widePairInput->Stats_ = widePair.Stats_;
    NQdb::TAggregateOperator widePairAggregate(NQdb::TestTypes(), widePairInput, {"x", "y", "z"}, {});
    EXPECT_FALSE(NQdb::NScheduler::ShouldUsePartialAggregate(
        widePairAggregate, settings));
    // A narrow known part leaves the decision to the partial phase.
    TStatsSource narrowKey({{"x", 10}}, 100'000'000);
    auto narrowKeyInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(narrowKey), "t");
    narrowKeyInput->Stats_ = narrowKey.Stats_;
    NQdb::TAggregateOperator narrowKeyAggregate(NQdb::TestTypes(), narrowKeyInput, {"x", "y"}, {});
    EXPECT_TRUE(NQdb::NScheduler::ShouldUsePartialAggregate(
        narrowKeyAggregate, settings));

    // A small input is not worth a second phase whatever its keys.
    TStatsSource small({{"x", 10}}, 1000);
    auto smallInput = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(small), "t");
    smallInput->Stats_ = small.Stats_;
    NQdb::TAggregateOperator smallAggregate(NQdb::TestTypes(), smallInput, {"y"}, {});
    EXPECT_FALSE(NQdb::NScheduler::ShouldUsePartialAggregate(
        smallAggregate, settings));

    settings.Aggregate.EnablePartial = false;
    EXPECT_FALSE(NQdb::NScheduler::ShouldUsePartialAggregate(
        unknownAggregate, settings));
}

TEST(StatsTest, AggregateCombineOperatorMergesPartialStates) {
    TStatsSource src({{"k", 10}, {"v", 100}}, 1000);
    auto input = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(src), "t");
    std::vector<NQdb::TAggregateSpec> aggregates{
        {.Name = "c", .Func = "count", .Arg = nullptr},
        {.Name = "s", .Func = "sum",
         .Arg = NQumir::MakeIntrusive<NQumir::NAst::TIdentExpr>(
             NQumir::TLocation{}, "v")},
        {.Name = "mn", .Func = "min",
         .Arg = NQumir::MakeIntrusive<NQumir::NAst::TIdentExpr>(
             NQumir::TLocation{}, "v")},
        {.Name = "mx", .Func = "max",
         .Arg = NQumir::MakeIntrusive<NQumir::NAst::TIdentExpr>(
             NQumir::TLocation{}, "v")},
    };
    NQdb::TAggregateOperator partial(NQdb::TestTypes(), input, {"k"}, std::move(aggregates));

    auto combine = NQdb::BuildAggregateCombineOperator(NQdb::TestTypes(), partial, {"k"});
    ASSERT_EQ(combine->Aggs().size(), 4u);
    EXPECT_EQ(combine->Aggs()[0].Func, "sum");
    EXPECT_EQ(combine->Aggs()[1].Func, "sum");
    EXPECT_EQ(combine->Aggs()[2].Func, "min");
    EXPECT_EQ(combine->Aggs()[3].Func, "max");
    for (const auto& aggregate : combine->Aggs()) {
        auto ident = NQumir::NAst::TMaybeNode<NQumir::NAst::TIdentExpr>(
            aggregate.Arg);
        ASSERT_TRUE(ident);
        EXPECT_EQ(ident.Cast()->Name, aggregate.Name);
    }
}

TEST(StatsTest, RowGroupHintCollectsNestedFilterChain) {
    TStatsSource src;
    auto source = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(src), "t");
    auto inner = NQdb::MakeFilter(NQdb::TestTypes(), source, "(> x 10)");
    ASSERT_TRUE(inner.has_value()) << inner.error().ToString();
    auto outer = NQdb::MakeFilter(NQdb::TestTypes(), *inner, "(< x 20)");
    ASSERT_TRUE(outer.has_value()) << outer.error().ToString();

    NQdb::AnnotateTypes(NQdb::TestTypes(), *outer, NQdb::TestAnnotation());
    NQdb::AttachRowGroupPredicates(*outer);

    ASSERT_TRUE(source->RowGroupPredicate());
    const auto hint = NQumir::NAst::NCore::PrintAst(
        source->RowGroupPredicate());
    EXPECT_NE(hint.find("&&"), std::string::npos);
    EXPECT_NE(hint.find("(> x 10)"), std::string::npos);
    EXPECT_NE(hint.find("(< x 20)"), std::string::npos);
}

// Project renames x -> y. Projection preserves row count and carries the
// source column's stats over to the projected (renamed) output column.
TEST(StatsTest, ProjectStatsPropagation) {
    TStatsSource src;
    NQdb::TOperatorPtr plan = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(src), "t");

    auto project = NQdb::MakeProject(NQdb::TestTypes(), plan, {{"y", "x"}}); // SELECT x AS y
    ASSERT_TRUE(project.has_value()) << project.error().ToString();
    plan = *project;

    NQdb::ApplyPlanPasses(NQdb::TestTypes(), plan, {.Annotation = NQdb::TestAnnotation()});

    ASSERT_TRUE(plan->Stats_ != nullptr) << "project got no propagated stats";
    // Project drops no rows: output row count == input row count.
    EXPECT_EQ(plan->Stats_->RowCount, 1000u);

    // The renamed column carries x's stats (ndv=100) under the output name.
    bool carried = false;
    for (const auto& [name, cs] : plan->Stats_->ColumnStats) {
        if (cs && cs->Domain && *cs->Domain == 100) {
            carried = true;
        }
    }
    EXPECT_TRUE(carried) << "projected column lost its stats";
}

// Inner join on x=y where the two sides have different key cardinalities.
// The equi-join key collapses to the smaller set, and - critically - this must
// happen copy-on-write: the shared source column stats stay untouched.
TEST(StatsTest, JoinKeyDomainCollapse) {
    TStatsSource left({{"x", 100}});
    TStatsSource right({{"y", 10}});
    auto l = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(left), "l");
    auto r = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(right), "r");

    auto join = NQdb::MakeJoin(NQdb::TestTypes(), l, r, {{"x", "y"}}, NQdb::EJoinType::Inner);
    ASSERT_TRUE(join.has_value()) << join.error().ToString();
    NQdb::TOperatorPtr plan = *join;

    NQdb::ApplyPlanPasses(NQdb::TestTypes(), plan, {.Annotation = NQdb::TestAnnotation()});

    ASSERT_TRUE(plan->Stats_ != nullptr) << "join got no propagated stats";
    // key collapses to min(100, 10) = 10 on both sides
    using TCounts = std::pair<uint64_t, uint64_t>;
    EXPECT_EQ(Counts(plan, "l.x"), TCounts(10, 10));
    EXPECT_EQ(Counts(plan, "r.y"), TCounts(10, 10));

    // copy-on-write: the source's own (shared) stats must NOT have been mutated
    EXPECT_EQ(left.Stats_->ColumnStats.at("x")->Domain.value_or(0), 100u);
    EXPECT_EQ(right.Stats_->ColumnStats.at("y")->Domain.value_or(0), 10u);
}

// 2^66 rows do not fit an integer.
TEST(StatsTest, JoinRowsAreBounded) {
    TStatsSource left({{"x", 1}}, 1ull << 33);
    TStatsSource right({{"y", 1}}, 1ull << 33);
    auto l = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(left), "l");
    auto r = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(right), "r");
    auto join = NQdb::MakeJoin(NQdb::TestTypes(), l, r, {{"x", "y"}}, NQdb::EJoinType::Inner);
    ASSERT_TRUE(join.has_value()) << join.error().ToString();
    NQdb::TOperatorPtr plan = *join;
    NQdb::ApplyPlanPasses(NQdb::TestTypes(), plan, {.Annotation = NQdb::TestAnnotation()});
    ASSERT_TRUE(plan->Stats_ != nullptr);
    EXPECT_EQ(plan->Stats_->RowCount, 1ull << 63);
}

// A side whose unmatched rows the join returns keeps the set of its key. Matched
// rows alone hold the values of the smaller set.
TEST(StatsTest, JoinKeyDomainOfUnmatchedRows) {
    using enum NQdb::EJoinType;
    struct TCase {
        NQdb::EJoinType Type;
        uint64_t Left;
        uint64_t Right;
        uint64_t LeftAfter; // 0: no statistics of the side after the join
        uint64_t RightAfter;
    };
    const std::vector<TCase> cases = {
        {Left, 100, 10, 100, 0},
        {Right, 10, 100, 0, 100},
        {Full, 100, 10, 100, 10},
        {Full, 10, 100, 10, 100},
        {LeftSemi, 100, 10, 10, 0},
        {RightSemi, 10, 100, 0, 10},
        {LeftAnti, 100, 10, 100, 0},
        {RightAnti, 10, 100, 0, 100},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(std::string(NQdb::JoinTypeName(c.Type)) + " " + std::to_string(c.Left) + " " + std::to_string(c.Right));
        TStatsSource left({{"x", c.Left}});
        TStatsSource right({{"y", c.Right}});
        auto l = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(left), "l");
        auto r = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(right), "r");
        auto join = NQdb::MakeJoin(NQdb::TestTypes(), l, r, {{"x", "y"}}, c.Type);
        ASSERT_TRUE(join.has_value()) << join.error().ToString();
        NQdb::TOperatorPtr plan = *join;
        NQdb::ApplyPlanPasses(NQdb::TestTypes(), plan, {.Annotation = NQdb::TestAnnotation()});
        ASSERT_TRUE(plan->Stats_ != nullptr);

        auto expectKey = [&](const std::string& name, uint64_t after) {
            auto it = plan->Stats_->ColumnStats.find(name);
            if (after == 0) {
                EXPECT_EQ(it, plan->Stats_->ColumnStats.end());
                return;
            }
            ASSERT_NE(it, plan->Stats_->ColumnStats.end());
            EXPECT_EQ(it->second->Domain, after);
        };
        expectKey("l.x", c.LeftAfter);
        expectKey("r.y", c.RightAfter);
    }
}

namespace {

// A dimension with keys x in [0, 1000) and a fact of 100000 rows whose key k
// references only [100, 200]: 101 keys, every one used.
class SharedKeyRangeStats : public ::testing::Test {
protected:
    SharedKeyRangeStats() {
        SetFactRange(100);
    }

    void SetFactRange(int64_t min) {
        auto& key = *Fact.Stats_->ColumnStats.at("k");
        key.MinValue = std::bit_cast<uint64_t>(min);
        key.MaxValue = std::bit_cast<uint64_t>(min + 100);
        key.Histogram.clear();
        for (int64_t v = min; v <= min + 100; v += 10) {
            key.Histogram.push_back(std::bit_cast<uint64_t>(v));
        }
    }

    // Estimated stats of `dimension JOIN fact ON x = k`, each of them filtered
    // by its predicate when there is one.
    NQdb::TStatsPtr Join(
        const char* dimensionPredicate = nullptr,
        const char* factPredicate = nullptr,
        NQdb::EJoinType type = NQdb::EJoinType::Inner)
    {
        auto input = [](TStatsSource& source, const char* name, const char* predicate) -> NQdb::TOperatorPtr {
            auto scan = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(source), name);
            if (!predicate) {
                return scan;
            }
            auto filter = NQdb::MakeFilter(NQdb::TestTypes(), scan, predicate);
            EXPECT_TRUE(filter.has_value()) << filter.error().ToString();
            return *filter;
        };
        auto join = NQdb::MakeJoin(NQdb::TestTypes(),
            input(Dim, "d", dimensionPredicate), input(Fact, "f", factPredicate), {{"x", "k"}}, type);
        EXPECT_TRUE(join.has_value()) << join.error().ToString();
        NQdb::TOperatorPtr plan = *join;
        NQdb::ApplyPlanPasses(NQdb::TestTypes(), plan, {.Annotation = NQdb::TestAnnotation()});
        return plan->Stats_;
    }

    TStatsSource Dim{{{"x", 1000}, {"y", 1000}}, 1000};
    TStatsSource Fact{{{"k", 101}}, 100000};
};

} // namespace

// Every fact row finds its dimension row: the keys outside the fact's range
// do not multiply it, not even the last one, which the histogram does not see.
TEST_F(SharedKeyRangeStats, UnfilteredDimensionMatchesEachFactRowOnce) {
    Dim.Stats_->ColumnStats.at("x")->Histogram.back() = std::bit_cast<uint64_t>(int64_t{999});
    for (const int64_t min : {100, 898}) {
        SetFactRange(min);
        auto stats = Join();
        ASSERT_TRUE(stats);
        EXPECT_NEAR(static_cast<double>(stats->RowCount), 100000.0, 1.0) << min;
    }
}

// The 50 dimension rows a filter keeps are judged against the 101 keys the
// fact references, not against all 1000 keys of the dimension.
TEST_F(SharedKeyRangeStats, FilteredDimensionIsJudgedWithinTheFactRange) {
    auto stats = Join("(< y 50)");
    ASSERT_TRUE(stats);
    EXPECT_NEAR(static_cast<double>(stats->RowCount), 50.0 * 100000.0 / 101.0, 1000.0);
}

// The condition on the fact's key leaves 50 of the 101 keys among which the filter places its
// 50 rows, and it is independent of the filter: half of them stay, in a semi join too.
TEST_F(SharedKeyRangeStats, ConditionOnTheOtherKeyIsIndependentOfTheFilter) {
    const double found = 50.0 * 50.0 / 101.0 * 100000.0 / 101.0;
    for (const auto type : {NQdb::EJoinType::Inner, NQdb::EJoinType::RightSemi}) {
        auto stats = Join("(< y 50)", "(< k 150)", type);
        ASSERT_TRUE(stats);
        EXPECT_NEAR(static_cast<double>(stats->RowCount), found, 500.0);
    }
}

// Nothing tells which keys of a fact without statistics lie in the cut set, so they are
// taken from the whole one.
TEST_F(SharedKeyRangeStats, CutSetDoesNotBoundAnUnknownKey) {
    Fact.Stats_->ColumnStats.erase("k");
    auto stats = Join("(< x 150)");
    ASSERT_TRUE(stats);
    EXPECT_NEAR(static_cast<double>(stats->RowCount), 150.0 * 100000.0 / 1000.0, 200.0);
}

// The join keeps 101 of the dimension's 1000 keys, those of the fact, so the
// joined key has the statistics of the fact's.
TEST_F(SharedKeyRangeStats, JoinedKeyTakesTheSmallerSet) {
    auto stats = Join();
    ASSERT_TRUE(stats);
    const auto& key = *stats->ColumnStats.at("d.x");
    EXPECT_EQ(key.Domain, 101u);
    EXPECT_EQ(key.Histogram, Fact.Stats_->ColumnStats.at("k")->Histogram);
    EXPECT_EQ(key.GetMinValue<int64_t>(), 100);
    EXPECT_EQ(key.GetMaxValue<int64_t>(), 200);
    // The dimension's own statistics stay as they are.
    EXPECT_FALSE(Dim.Stats_->ColumnStats.at("x")->Histogram.empty());
}

// The join order estimates keys before CoerceJoinKeys. The stored bits of a double
// do not read as an integer, so keys of two types keep their own sets.
TEST_F(SharedKeyRangeStats, KeysOfTwoTypesKeepTheirSets) {
    Fact.Cols[0].Type = NQdb::TestTypes().MakeFloat();
    auto dimension = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(Dim), "d");
    dimension->SetAlias(NQdb::TestTypes(), "d");
    auto fact = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(Fact), "f");
    fact->SetAlias(NQdb::TestTypes(), "f");
    auto join = NQumir::MakeIntrusive<NQdb::TJoinOperator>(NQdb::TestTypes(),
        dimension, fact, std::vector<NQdb::TJoinKey>{{.Left = "d.x", .Right = "f.k"}}, NQdb::EJoinType::Inner, nullptr);
    auto stats = Estimate(join);
    ASSERT_TRUE(stats);
    EXPECT_EQ(stats->ColumnStats.at("d.x")->Histogram, Dim.Stats_->ColumnStats.at("x")->Histogram);
}

// A join with a 10-row table keeps about 10 dimension rows, and the
// statistics do not say where their keys lie. The fact's range must not
// shrink them to the tenth the dimension's histogram would place inside it.
TEST_F(SharedKeyRangeStats, SelectedKeysAreNotSpreadByTheBaseHistogram) {
    TStatsSource small({{"z", 10}}, 10);
    NQdb::TOperatorPtr dimension = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(Dim), "d");
    NQdb::TOperatorPtr selector = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(small), "s");
    NQdb::TOperatorPtr fact = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(Fact), "f");
    auto selected = NQdb::MakeJoin(NQdb::TestTypes(), dimension, selector, {{"y", "z"}}, NQdb::EJoinType::Inner);
    ASSERT_TRUE(selected.has_value()) << selected.error().ToString();
    auto join = NQdb::MakeJoin(NQdb::TestTypes(), *selected, fact, {{"x", "k"}}, NQdb::EJoinType::Inner);
    ASSERT_TRUE(join.has_value()) << join.error().ToString();
    // No reordering: the dimension is joined with the 10 rows first.
    NQdb::TOperatorPtr plan = *join;
    NQdb::AssignSourceAliases(NQdb::TestTypes(), plan);
    NQdb::QualifyColumns(NQdb::TestTypes(), plan);
    NQdb::AnnotateTypes(NQdb::TestTypes(), plan, NQdb::TestAnnotation());
    auto stats = Estimate(plan);
    ASSERT_TRUE(stats);
    const double selectedRows = static_cast<double>((*selected)->Stats_->RowCount);
    EXPECT_NEAR(selectedRows, 10.0, 1.0);
    EXPECT_NEAR(static_cast<double>(stats->RowCount), selectedRows * 100000.0 / 101.0, 100.0);
}

// Join ordering estimates a join as the plan does. The dimension rows that
// the 10-row table selects keep their keys within the fact's range, so each
// finds 100000 / 101 fact rows. Fixed selectivities of the two pairs would
// spread the selected keys over the dimension's range and give a tenth of
// that.
TEST_F(SharedKeyRangeStats, JoinOrderEstimatesKeysAnotherJoinSelected) {
    TStatsSource small({{"z", 10}}, 10);
    std::vector<NQdb::TOperatorPtr> leaves{
        NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(Dim), "d"),
        NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(small), "s"),
        NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(Fact), "f"),
    };
    for (auto& leaf : leaves) {
        NQdb::AssignSourceAliases(NQdb::TestTypes(), leaf);
        NQdb::QualifyColumns(NQdb::TestTypes(), leaf);
        NQdb::AnnotateTypes(NQdb::TestTypes(), leaf, NQdb::TestAnnotation());
        Estimate(leaf);
    }
    NQdb::TConstEvaluator evaluator(NQdb::TestTypes(), NQdb::TestAnnotation());
    auto tree = NQdb::NCbo::DpccpJoinOrder(
        NQdb::TestTypes(), leaves, {{"d.y", "s.z"}, {"d.x", "f.k"}}, {}, evaluator);
    ASSERT_TRUE(tree && tree->Stats_);
    auto join = NQdb::TMaybeOp<NQdb::TJoinOperator>(tree);
    ASSERT_TRUE(join);
    auto selected = NQdb::TMaybeOp<NQdb::TJoinOperator>(join.Cast()->Left())
        ? join.Cast()->Left()
        : join.Cast()->Right();
    const double selectedRows = static_cast<double>(selected->Stats_->RowCount);
    EXPECT_NEAR(selectedRows, 10.0, 1.0);
    EXPECT_NEAR(static_cast<double>(tree->Stats_->RowCount), selectedRows * 100000.0 / 101.0, 100.0);
}

// An anti join looks for rows without a match, so the keys of a filtered side are spread over
// its whole range. The fact's range has a tenth of the dimension's keys: nine tenths of the
// kept ones are not there, and half of the keys match half of the fact's rows.
TEST_F(SharedKeyRangeStats, AntiJoinSpreadsTheKeysOfAFilter) {
    using enum NQdb::EJoinType;
    EXPECT_NEAR(static_cast<double>(Join("(< y 50)", nullptr, LeftAnti)->RowCount), 45.0, 1.0);
    EXPECT_NEAR(static_cast<double>(Join("(< y 500)", nullptr, LeftAnti)->RowCount), 450.0, 5.0);
    EXPECT_NEAR(static_cast<double>(Join("(< y 500)", nullptr, RightAnti)->RowCount), 50000.0, 1000.0);
}

TEST_F(SharedKeyRangeStats, DisjointKeyRangesMatchNothing) {
    SetFactRange(2000);
    auto stats = Join();
    ASSERT_TRUE(stats);
    EXPECT_EQ(stats->RowCount, 1u);
}

namespace {

// A relation with a composite key (item, ticket) of the given NDVs.
struct TKeyedRelation {
    std::string Name;
    TStatsSource Source;

    TKeyedRelation(std::string name, uint64_t rows, uint64_t items, uint64_t tickets)
        : Name(name)
        , Source({{name + "_item", items}, {name + "_ticket", tickets}}, rows)
    {}
};

NQdb::TOperatorPtr Scan(TStatsSource& source, const std::string& name) {
    return NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(source), name);
}

// Rows of `left JOIN right` on `keys`.
uint64_t JoinRows(
    NQdb::TOperatorPtr left,
    NQdb::TOperatorPtr right,
    std::vector<std::pair<std::string, std::string>> keys,
    NQdb::EJoinType type = NQdb::EJoinType::Inner)
{
    auto join = NQdb::MakeJoin(NQdb::TestTypes(), left, right, std::move(keys), type);
    EXPECT_TRUE(join.has_value()) << join.error().ToString();
    NQdb::TOperatorPtr plan = *join;
    NQdb::AssignSourceAliases(NQdb::TestTypes(), plan);
    NQdb::QualifyColumns(NQdb::TestTypes(), plan);
    NQdb::AnnotateTypes(NQdb::TestTypes(), plan, NQdb::TestAnnotation());
    return Estimate(plan)->RowCount;
}

// Rows of `left JOIN right` on the composite key.
uint64_t CompositeKeyJoinRows(TKeyedRelation& left, TKeyedRelation& right) {
    return JoinRows(Scan(left.Source, left.Name), Scan(right.Source, right.Name),
        {{left.Name + "_item", right.Name + "_item"}, {left.Name + "_ticket", right.Name + "_ticket"}});
}

} // namespace

// Returns reference a subset of the sales tickets, so the smaller relation
// references the larger: each return finds its sale, and the join keeps the
// returns, not the sales.
TEST(CompositeKeyStats, SmallerRelationCanReferenceTheLarger) {
    TKeyedRelation sales("s", 1000, 100, 400);
    TKeyedRelation returns("r", 300, 100, 200);
    EXPECT_NEAR(static_cast<double>(CompositeKeyJoinRows(sales, returns)), 300.0, 3.0);
    EXPECT_NEAR(static_cast<double>(CompositeKeyJoinRows(returns, sales)), 300.0, 3.0);
}

// A key column with as many values as rows makes its relation, here the
// larger one, the referenced one.
TEST(CompositeKeyStats, UniqueKeyColumnIsReferenced) {
    TKeyedRelation orders("o", 1000, 100, 1000);
    TKeyedRelation lines("l", 600, 100, 300);
    EXPECT_NEAR(static_cast<double>(CompositeKeyJoinRows(lines, orders)), 600.0, 6.0);
}

// When the NDVs agree, as for lineitem and partsupp, the smaller relation is
// taken as the referenced one.
TEST(CompositeKeyStats, EqualDomainsReferenceTheSmallerRelation) {
    TKeyedRelation lineitem("l", 6000, 200, 10);
    TKeyedRelation partsupp("p", 800, 200, 10);
    EXPECT_NEAR(static_cast<double>(CompositeKeyJoinRows(lineitem, partsupp)), 6000.0, 60.0);
}

// Each of the 600 lines of a tenth of the items finds its one of the 800 combinations,
// whether the condition is on one side or on both, where it leaves a tenth of them. The
// lines hold only the 80 combinations of these items.
TEST(CompositeKeyStats, CutSetLeavesItsPartOfTheKey) {
    TKeyedRelation lineitem("l", 6000, 200, 10);
    TKeyedRelation partsupp("p", 800, 200, 10);
    auto firstItems = [](TKeyedRelation& relation) {
        auto filter = NQdb::MakeFilter(NQdb::TestTypes(), Scan(relation.Source, relation.Name),
            "(< " + relation.Name + "_item 100)");
        EXPECT_TRUE(filter.has_value()) << filter.error().ToString();
        return *filter;
    };
    for (const auto& lines : {Scan(lineitem.Source, "l"), firstItems(lineitem)}) {
        const uint64_t rows = JoinRows(
            lines, firstItems(partsupp), {{"l_item", "p_item"}, {"l_ticket", "p_ticket"}});
        EXPECT_NEAR(static_cast<double>(rows), 600.0, 6.0);
    }
    const uint64_t rows = JoinRows(Scan(partsupp.Source, "p"), firstItems(lineitem),
        {{"p_item", "l_item"}, {"p_ticket", "l_ticket"}}, NQdb::EJoinType::LeftSemi);
    EXPECT_NEAR(static_cast<double>(rows), 80.0, 1.0);
}

// The largest ticket of an item is a part of the key (item, ticket), which has at most the
// rows of lineitem. So each of the 200 items finds a row; as a separate key of 100 values
// the ticket would leave 60.
TEST(CompositeKeyStats, ComputedColumnBelongsToTheKey) {
    TKeyedRelation lineitem("l", 6000, 200, 100);
    TStatsSource items({{"g_item", 200}}, 200);
    auto largest = NQdb::MakeProject(NQdb::TestTypes(), Scan(items, "g"),
        {{"g_item", "g_item"}, {"ticket", "(+ g_item 0)"}});
    ASSERT_TRUE(largest.has_value()) << largest.error().ToString();
    const uint64_t rows = JoinRows(
        Scan(lineitem.Source, "l"), *largest, {{"l_item", "g_item"}, {"l_ticket", "ticket"}});
    EXPECT_NEAR(static_cast<double>(rows), 200.0, 2.0);
}

// The day joins another relation than the other two columns, so it is a key of its own:
// every row finds its part and its day, one of 30.
TEST(CompositeKeyStats, PairOfAnotherRelationIsSeparate) {
    TStatsSource lineitem({{"l_item", 200}, {"l_ticket", 10}, {"l_day", 30}}, 6000);
    TKeyedRelation partsupp("p", 800, 200, 10);
    TStatsSource days({{"d_day", 30}}, 30);
    auto both = NQdb::MakeJoin(NQdb::TestTypes(),
        Scan(partsupp.Source, "p"), Scan(days, "d"), {}, NQdb::EJoinType::Inner);
    ASSERT_TRUE(both.has_value()) << both.error().ToString();
    const uint64_t rows = JoinRows(
        Scan(lineitem, "l"), *both, {{"l_item", "p_item"}, {"l_ticket", "p_ticket"}, {"l_day", "d_day"}});
    EXPECT_NEAR(static_cast<double>(rows), 6000.0, 60.0);
}

// 1000 rows; x is i64, n is Nullable<i64> with 250 NULLs, f and g are f64;
// ndv 100 each.
class SelfEqualityStats : public ::testing::Test {
protected:
    SelfEqualityStats() {
        Src.Cols[1].Type = NQdb::MakeNullableType(NQdb::TestTypes(), Src.Cols[1].Type);
        Src.Stats_->ColumnStats.at("n")->NullCount = 250;
        Src.Cols[2].Type = NQdb::TestTypes().MakeFloat();
        Src.Cols[3].Type = NQdb::TestTypes().MakeFloat();
        Source = NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(Src), "");
        Source->SetAlias(NQdb::TestTypes(), "t");
    }

    // Row estimate of a filter over the source, with the predicate as written.
    uint64_t Rows(const std::string& predicate) {
        auto filter = NQdb::MakeFilter(NQdb::TestTypes(), Source, predicate);
        EXPECT_TRUE(filter.has_value()) << filter.error().ToString();
        return Estimate(*filter)->RowCount;
    }

    TStatsSource Src{{{"x", 100}, {"n", 100}, {"f", 100}, {"g", 100}}, 1000};
    NQumir::TIntrusivePtr<NQdb::TSourceOperator> Source;
};

TEST_F(SelfEqualityStats, ColumnEqualToItselfKeepsNonNullRows) {
    EXPECT_EQ(Rows("(== |t.x| |t.x|)"), 1000u);
    EXPECT_EQ(Rows("(== |t.n| |t.n|)"), 750u);
    // Two different columns are still estimated through NDV, over the rows
    // where neither is NULL: 1000 * 0.75 / 100.
    EXPECT_EQ(Rows("(== |t.x| |t.n|)"), 7u);
}

TEST_F(SelfEqualityStats, ColumnUnequalToItselfKeepsNoRows) {
    EXPECT_EQ(Rows("(!= |t.x| |t.x|)"), 1u); // estimates never go below one row
}

// A float column may hold NaN, which is unequal to itself, and the statistics
// do not count NaNs. Its self-comparisons get the estimate of any two columns.
TEST_F(SelfEqualityStats, FloatColumnKeepsTheGeneralEstimate) {
    EXPECT_EQ(Rows("(== |t.f| |t.f|)"), Rows("(== |t.f| |t.g|)"));
    EXPECT_EQ(Rows("(!= |t.f| |t.f|)"), Rows("(!= |t.f| |t.g|)"));
    EXPECT_LT(Rows("(== |t.f| |t.f|)"), 1000u);
    EXPECT_GT(Rows("(!= |t.f| |t.f|)"), 1u);
}

// The shape decorrelation leaves under a correlated aggregate (TPC-H Q17).
TEST_F(SelfEqualityStats, GroupEstimateIsNotCappedBySelfEquality) {
    auto filter = NQdb::MakeFilter(NQdb::TestTypes(),
        NQumir::MakeIntrusive<NQdb::TSourceOperator>(NQdb::TestTypes(), Borrow(Src), "t"), "(== x x)");
    ASSERT_TRUE(filter.has_value()) << filter.error().ToString();
    NQdb::TOperatorPtr plan = NQumir::MakeIntrusive<NQdb::TAggregateOperator>(NQdb::TestTypes(),
        *filter, std::vector<std::string>{"x"}, std::vector<NQdb::TAggregateSpec>{});

    NQdb::ApplyPlanPasses(NQdb::TestTypes(), plan, {.Annotation = NQdb::TestAnnotation()});

    ASSERT_TRUE(plan->Stats_);
    EXPECT_EQ(plan->Stats_->RowCount, 100u); // one group per distinct x
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
