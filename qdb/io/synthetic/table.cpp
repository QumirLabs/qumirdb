#include "table.h"

#include <qdb/plan/types/literals.h>
#include <qdb/utils/config.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <numeric>
#include <ranges>
#include <utility>

namespace NQdb {

namespace {

// Bounded so that the wait for the next row, at most a second of virtual time, stays far within the
// range of the clock.
constexpr double MinSpeed = 0.001;

const NUtils::TConfigSchema& SpecSchema() {
    static const NUtils::TConfigSchema schema = [] {
        NUtils::TConfigSchema result;
        result.Section("synthetic")
            .Int("seed", 0, "the seed of every value")
            .Int("partitions", 1, "the partitions, each a stream of its own", 1, 1024)
            // Bounded so that row * 10^6 never overflows.
            .Int("rows", 0, "the rows of each partition", 0, std::numeric_limits<int64_t>::max() / 1'000'000)
            .String("start", "1970-01-01T00:00:00Z", "the event time of the first row, a timestamp")
            .Int("rate", 1, "the rows of each partition per virtual second", 1)
            .Int("jitter", 0, "the most the time of a row goes back from the clock, in microseconds")
            .String("speed", "", std::format("virtual seconds per second of wall clock from the first read of a scan, "
                "a number >= {}; without it a scan reads as fast as the query takes its rows", MinSpeed))
            .String("time", "", "the name of the time column, a TIMESTAMP")
            .String("columns", "",
                "the other columns, comma-separated: <name> partition, or <name> i64 <min> <max>");
        AddDedupKeys(AddLatenessKeys(result));
        return result;
    }();
    return schema;
}

// The words of `text`, split at blanks.
std::vector<std::string_view> Words(std::string_view text) {
    constexpr std::string_view blanks = " \t";
    std::vector<std::string_view> words;
    for (size_t begin = text.find_first_not_of(blanks); begin != std::string_view::npos;) {
        const size_t end = std::min(text.find_first_of(blanks, begin), text.size());
        words.push_back(text.substr(begin, end - begin));
        begin = text.find_first_not_of(blanks, end);
    }
    return words;
}

std::optional<int64_t> ParseInteger(std::string_view text) {
    int64_t value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc() || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

std::optional<double> ParseSpeed(std::string_view text) {
    double value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc() || end != text.data() + text.size() || !std::isfinite(value) || value < MinSpeed) {
        return std::nullopt;
    }
    return value;
}

std::expected<TSyntheticColumn, std::string> ParseColumn(std::string_view text) {
    const auto words = Words(text);
    if (words.size() == 2 && words[1] == "partition") {
        return TSyntheticColumn{.Name = std::string(words[0]), .Kind = TSyntheticColumn::EKind::Partition};
    }
    if (words.size() != 4 || words[1] != "i64") {
        return std::unexpected("expected '<name> partition' or '<name> i64 <min> <max>'");
    }
    const auto min = ParseInteger(words[2]);
    const auto max = ParseInteger(words[3]);
    if (!min || !max) {
        return std::unexpected(std::format("'{}' is not an integer", min ? words[3] : words[2]));
    }
    if (*min > *max) {
        return std::unexpected("the min is above the max");
    }
    return TSyntheticColumn{
        .Name = std::string(words[0]),
        .Kind = TSyntheticColumn::EKind::Integer,
        .Min = *min,
        .Max = *max,
    };
}

} // namespace

std::expected<std::shared_ptr<const TSyntheticTable>, NQumir::TError> TSyntheticTable::Load(
    std::string_view text, std::string path)
{
    auto fail = [&](const std::string& message) {
        return std::unexpected(NQumir::TError(path + ": " + message));
    };
    auto invalid = [&](std::string_view key, std::string_view value, const std::string& why) {
        return fail(std::format("[synthetic] invalid value '{}' for '{}': {}", value, key, why));
    };
    NUtils::TConfig config(SpecSchema());
    // The errors of the reader name the table and the line.
    if (auto loaded = config.LoadString(text, path); !loaded) {
        return std::unexpected(NQumir::TError(loaded.error()));
    }
    for (const auto* key : {"rows", "rate"}) {
        if (!config.IsSet("synthetic", key)) {
            return fail(std::format("no value for '{}' in [synthetic]", key));
        }
    }
    const auto& time = config.GetString("synthetic", "time");
    if (Words(time).size() != 1) {
        return invalid("time", time, "expected the name of the time column");
    }
    const auto& startText = config.GetString("synthetic", "start");
    const auto start = ParseTimestamp(startText);
    if (!start) {
        return invalid("start", startText, start.error());
    }
    auto spec = std::make_shared<TSyntheticSpec>(TSyntheticSpec{
        .Seed = static_cast<uint64_t>(config.GetInt("synthetic", "seed")),
        .Partitions = config.GetInt("synthetic", "partitions"),
        .Rows = config.GetInt("synthetic", "rows"),
        .Start = *start,
        .Rate = config.GetInt("synthetic", "rate"),
        .Jitter = config.GetInt("synthetic", "jitter"),
        .Lateness = LatenessOf(config, "synthetic"),
        .Columns = {TSyntheticColumn{.Name = time, .Kind = TSyntheticColumn::EKind::Time}},
    });
    if (config.IsSet("synthetic", "speed")) {
        const auto& speed = config.GetString("synthetic", "speed");
        spec->Speed = ParseSpeed(speed);
        if (!spec->Speed) {
            return invalid("speed", speed, std::format("expected a number >= {}", MinSpeed));
        }
    }
    if (const auto& columns = config.GetString("synthetic", "columns"); !columns.empty()) {
        for (const auto item : std::views::split(std::string_view(columns), ',')) {
            const auto column = ParseColumn(std::string_view(item.begin(), item.end()));
            if (!column) {
                return invalid("columns", columns, column.error());
            }
            spec->Columns.push_back(*column);
        }
    }
    for (auto column = spec->Columns.begin(); column != spec->Columns.end(); ++column) {
        if (std::ranges::contains(spec->Columns.begin(), column, column->Name, &TSyntheticColumn::Name)) {
            return fail(std::format("[synthetic] column '{}' appears twice", column->Name));
        }
    }
    auto dedup = DedupOf(config, "synthetic");
    if (!dedup) {
        return fail(dedup.error());
    }
    if (*dedup && !std::ranges::contains(spec->Columns, (*dedup)->Key, &TSyntheticColumn::Name)) {
        return fail(std::format("'dedup_key = {}' in [synthetic]: the table has no such column", (*dedup)->Key));
    }
    spec->Dedup = std::move(*dedup);
    if (spec->Rows > 0
        && spec->Start > std::numeric_limits<int64_t>::max() - (spec->Rows - 1) * 1'000'000 / spec->Rate)
    {
        return fail("[synthetic] the event time of the last row is past the i64 range");
    }
    if (spec->Start < std::numeric_limits<int64_t>::min() + spec->Jitter) {
        return fail("[synthetic] the event time of the first row less the jitter is before the i64 range");
    }
    return std::shared_ptr<const TSyntheticTable>(new TSyntheticTable(std::move(path), std::move(spec)));
}

TSyntheticTable::TSyntheticTable(std::string path, std::shared_ptr<const TSyntheticSpec> spec)
    : Path_(std::move(path))
    , Spec_(std::move(spec))
{}

std::unique_ptr<ISource> TSyntheticTable::MakeSource(
    std::optional<std::vector<int>> rowGroups,
    std::optional<std::unordered_set<std::string>> restrictedColumns,
    std::vector<TDictionaryColumn>,
    std::shared_ptr<TStringCodes>) const
{
    std::vector<int> partitions;
    if (rowGroups) {
        partitions = std::move(*rowGroups);
    } else {
        partitions.resize(static_cast<size_t>(Spec_->Partitions));
        std::iota(partitions.begin(), partitions.end(), 0);
    }
    return std::make_unique<TSyntheticSource>(Path_, Spec_, std::move(partitions), restrictedColumns);
}

TSchema TSyntheticTable::Schema(NQumir::NAst::TTypeFactory& types) const {
    std::vector<size_t> positions(Spec_->Columns.size());
    std::iota(positions.begin(), positions.end(), 0);
    return SyntheticSchema(types, *Spec_, positions);
}

const TStatsPtr TSyntheticTable::Stats() const {
    return nullptr;
}

const std::string& TSyntheticTable::Path() const {
    return Path_;
}

std::unique_ptr<IRowLookupSource> TSyntheticTable::MakeLookupSource() const {
    return nullptr;
}

bool TSyntheticTable::IsStream() const {
    return true;
}

std::optional<std::string> TSyntheticTable::TimeColumn() const {
    return Spec_->Columns.front().Name;
}

TLateness TSyntheticTable::Lateness() const {
    return Spec_->Lateness;
}

std::optional<TDedup> TSyntheticTable::Dedup() const {
    return Spec_->Dedup;
}

std::vector<NScheduler::TScanRowGroup> TSyntheticTable::PruneRowGroups(
    NQumir::NAst::TTypeFactory&,
    const NQumir::NAst::TExprPtr&,
    std::string_view,
    const NKernel::TAnnotationContext&,
    std::ostream*,
    const std::unordered_set<std::string>*) const
{
    std::vector<NScheduler::TScanRowGroup> partitions(static_cast<size_t>(Spec_->Partitions));
    for (size_t partition = 0; partition < partitions.size(); ++partition) {
        partitions[partition] = {.RowGroup = partition, .RowCount = Spec_->Rows};
    }
    return partitions;
}

} // namespace NQdb
