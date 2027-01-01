#pragma once

#include "test_batch.h"
#include "test_types.h"

#include <qdb/io/io.h>
#include <qdb/io/schema.h>
#include <qdb/io/table.h>
#include <qdb/plan/ops/operator.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/types/type_text.h>
#include <qdb/lang/sexp/parser.h>

#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/type.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace NQdb {

// A plan operator over a test-owned table that outlives the plan.
inline std::shared_ptr<ITable> Borrow(ITable& table) {
    return std::shared_ptr<ITable>(std::shared_ptr<ITable>{}, &table);
}

// Scan specs find a table by path, so every test table needs its own.
inline std::string NextMockTablePath() {
    static std::atomic<uint64_t> next = 0;
    return "mock:" + std::to_string(next++);
}

// NextFiltered of a test source: its next batch, filtered whole.
inline bool NextFilteredBatch(ISource& source, TRowSet& rowSet, IScanFilter& filter) {
    if (!source.Next(rowSet)) {
        return false;
    }
    FilterBatch(rowSet, filter);
    return true;
}

// Reads the table's own cursor, like the lanes that used to share one source:
// lanes split its batches and a drained table stays drained.
struct TMockReader final : ISource {
    explicit TMockReader(ISource& table)
        : Table(table)
    {}

    TSchema Schema(NQumir::NAst::TTypeFactory& types) const override { return Table.Schema(types); }
    const TStatsPtr Stats() const override { return Table.Stats(); }
    bool Next(TRowSet& rowSet) override { return Table.Next(rowSet); }

    bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) override {
        return Table.NextFiltered(rowSet, filter);
    }

    void TrackEventTime(const std::string& column, uint64_t maxDedupKeys) override {
        Table.TrackEventTime(column, maxDedupKeys);
    }

    uint64_t Watermark() const override {
        return Table.Watermark();
    }

    ISource& Table;
};

// Disambiguates the column-schema constructor from the plain name list one.
struct TMockColumns {};

// Its column types are kept in TestTypes() and rebuilt in the factory a schema is
// asked for, as a table builds them in the factory of the query.
struct TMockSource : ISource, ITable {
    std::vector<std::string> Names; // owns backing strings (TColumnSchema::Name is a view)
    std::vector<TColumnSchema> Cols;
    std::vector<TRowSet> Batches;
    size_t Index = 0;
    std::string Path_ = NextMockTablePath();
    bool Stream = false;
    TLateness Lateness_;
    // TrackEventTime: an i64 column, whose last non-NULL time is W; the order is not checked.
    std::optional<size_t> EventTime;
    uint64_t LastTime = 0;

    TMockSource() = default;

    // Column names (+ optional per-column types, default i64) and optional batches.
    explicit TMockSource(
        std::vector<std::string> names,
        std::vector<TRowSet> batches = {},
        std::vector<NQumir::NAst::TTypePtr> types = {})
        : Names(std::move(names))
        , Batches(std::move(batches))
    {
        BuildFromNames(types);
    }

    // Same, with the (types, batches) argument order some tests use.
    TMockSource(
        std::vector<std::string> names,
        std::vector<NQumir::NAst::TTypePtr> types,
        std::vector<TRowSet> batches)
        : Names(std::move(names))
        , Batches(std::move(batches))
    {
        BuildFromNames(types);
    }

    // Explicit column schema (+ optional batches); names are copied into Names so
    // the schema stays valid after the caller's columns go away.
    explicit TMockSource(
        TMockColumns,
        std::vector<TColumnSchema> columns,
        std::vector<TRowSet> batches = {})
        : Batches(std::move(batches))
    {
        Names.reserve(columns.size());
        for (const auto& column : columns) {
            Names.emplace_back(column.Name);
        }
        Cols.reserve(columns.size());
        for (size_t i = 0; i < columns.size(); ++i) {
            Cols.push_back({Names[i], columns[i].Type});
        }
    }

    TSchema Schema(NQumir::NAst::TTypeFactory& types) const override {
        TSchema schema;
        for (const auto& column : Cols) {
            schema.Columns.push_back({column.Name, ParseTypeText(types, PrintTypeText(column.Type))});
        }
        return schema;
    }
    const TStatsPtr Stats() const override { return nullptr; }
    const std::string& Path() const override { return Path_; }

    bool IsStream() const override {
        return Stream;
    }

    TLateness Lateness() const override {
        return Lateness_;
    }

    bool Next(TRowSet& rowSet) override {
        if (Index >= Batches.size()) {
            return false;
        }
        rowSet = Batches[Index++];
        if (EventTime) {
            const auto& times = rowSet.Columns[*EventTime];
            for (int64_t row = 0; row < rowSet.RowCount; ++row) {
                const auto bit = row + times.MaskBitOffset;
                if (times.Mask && !((times.Mask[bit / 8] >> (bit % 8)) & 1)) {
                    continue;
                }
                int64_t time = 0;
                std::memcpy(&time, times.Data + row * sizeof(time), sizeof(time));
                LastTime = time < 0 ? 0 : static_cast<uint64_t>(time);
            }
        }
        return true;
    }

    bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) override {
        return NextFilteredBatch(*this, rowSet, filter);
    }

    void TrackEventTime(const std::string& column, uint64_t /*maxDedupKeys*/) override {
        const auto found = std::ranges::find(Names, column);
        if (found == Names.end()) {
            throw std::logic_error("mock source: no column " + column);
        }
        EventTime = static_cast<size_t>(found - Names.begin());
    }

    uint64_t Watermark() const override {
        return LastTime;
    }

    std::unique_ptr<IRowLookupSource> MakeLookupSource() const override {
        return nullptr;
    }

    // Columns are ignored: the mock always emits its whole schema.
    std::unique_ptr<ISource> MakeSource(
        std::optional<std::vector<int>>,
        std::optional<std::unordered_set<std::string>>,
        std::vector<TDictionaryColumn>,
        std::shared_ptr<TStringCodes>) const override
    {
        return std::make_unique<TMockReader>(const_cast<TMockSource&>(*this));
    }

    std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
        NQumir::NAst::TTypeFactory&,
        const NQumir::NAst::TExprPtr&,
        std::string_view,
        const NQdb::NKernel::TAnnotationContext&,
        std::ostream*,
        const std::unordered_set<std::string>*) const override
    {
        // One group keeps the mock a single scan lane.
        int64_t rows = 0;
        for (const auto& batch : Batches) {
            rows += batch.RowCount;
        }
        return {{.RowGroup = 0, .RowCount = rows}};
    }

private:
    void BuildFromNames(const std::vector<NQumir::NAst::TTypePtr>& types) {
        Cols.reserve(Names.size());
        for (size_t i = 0; i < Names.size(); ++i) {
            Cols.push_back({
                Names[i],
                (i < types.size() && types[i])
                    ? types[i]
                    : TestTypes().MakeInteger(
                          NQumir::NAst::TIntegerType::I64),
            });
        }
    }
};

// A mock table that owns its batches: TMockTable t({"k", "v"}, TBatch(I64({1, 2}), Str({"a", "b"}))).
// The first batch gives the column types.
class TMockTable : public TMockSource {
public:
    TMockTable(std::vector<std::string> names, std::vector<TBatch> batches)
        : TMockSource(std::move(names), {}, batches.at(0).Types())
        , Owned_(std::move(batches))
    {
        Batches = Lend(Owned_);
    }

    template <class... TBatches>
    explicit TMockTable(std::vector<std::string> names, TBatches... batches)
        : TMockTable(std::move(names), std::vector<TBatch>{std::move(batches)...})
    {
    }

    // The batches of a copy would point into the original.
    TMockTable(TMockTable&&) = default;

private:
    std::vector<TBatch> Owned_;
};

// Minimal operator carrying a fixed output schema, used to wire plan nodes without real sources.
class TFakeSource : public IOperator {
public:
    static constexpr const char* OpId = "fake_source";

    explicit TFakeSource(std::vector<std::pair<std::string, NQumir::NAst::TTypePtr>> fields)
    {
        auto schema = TestTypes().MakeStruct(std::move(fields));
        Type = TestTypes().MakeFunction(std::vector<NQumir::NAst::TTypePtr>{}, schema);
    }

    std::string_view RelName() const override
    {
        return OpId;
    }

    std::vector<TColumnReference> ColumnReferences() const override
    {
        return {};
    }

    const std::string ToString() const override
    {
        return "(rel fake_source)";
    }
};

// Parses `sexp` as a plan whose (rel source "...") leaf is backed by `source`, runs
// AnnotateTypes + ApplyColumnPruning, and returns the resulting logical plan root.
inline TOperatorPtr ParsePlan(const std::string& sexp, ITable& source)
{
    NSexp::TRelParserOptions opts;
    opts.SourceFactory = [&](std::string_view path, NQumir::TLocation) -> TOperatorPtr {
        return NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(source), std::string(path));
    };
    opts.CteRegistry =
        std::make_shared<std::unordered_map<uint32_t, TCteDefinitionPtr>>();

    NQumir::NAst::NCore::TParser parser(TestTypes());
    for (auto& [name, fn] : NSexp::MakeRelParsers(std::move(opts))) {
        parser.NodeParsers[name] = std::move(fn);
    }

    std::istringstream in(sexp);
    NQumir::NAst::NCore::TTokenStream ts(in);
    auto result = parser.Parse(ts);
    if (!result.has_value()) {
        throw std::runtime_error(result.error().ToString());
    }

    auto root = NQumir::StaticPointerCast<IOperator>(result.value());
    AnnotateTypes(TestTypes(), root, TestAnnotation());
    ApplyColumnPruning(TestTypes(), root);
    return root;
}

// A mock table whose statistics give the planner a row count and per-column NDVs.
class TNdvMockSource final : public TMockSource {
public:
    TNdvMockSource(
        std::vector<std::string> names,
        std::vector<NQumir::NAst::TTypePtr> types,
        uint64_t rows,
        std::vector<uint64_t> ndvs)
        : TMockSource(std::move(names), {}, std::move(types))
        , Stats_(std::make_shared<TStats>())
    {
        Stats_->RowCount = rows;
        for (size_t i = 0; i < Names.size(); ++i) {
            auto column = std::make_shared<TStats::TColumnStats>();
            column->Domain = ndvs[i];
            Stats_->ColumnStats[Names[i]] = std::move(column);
        }
    }

    const TStatsPtr Stats() const override {
        return Stats_;
    }

private:
    TStatsPtr Stats_;
};

} // namespace NQdb
