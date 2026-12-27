#include "table.h"

#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/utils/config.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <format>
#include <limits>
#include <numeric>
#include <ranges>
#include <utility>

namespace NQdb {

namespace {

const NUtils::TConfigSchema& FileSchema() {
    static const NUtils::TConfigSchema schema = [] {
        NUtils::TConfigSchema result;
        result.Section("synthetic")
            .String("seed", "0", "the seed of every value: an unsigned 64-bit integer")
            .Int("partitions", 1, "the partitions, each a stream of its own", 1, 1024)
            // Bounded so that row * 10^6 never overflows.
            .Int("rows", 0, "the rows of each partition", 0, std::numeric_limits<int64_t>::max() / 1'000'000)
            .String("start", "", "the event time of the first row: a timestamp, or microseconds for an i64 time")
            .Int("rate", 1, "the rows of each partition per virtual second", 1)
            .String("time", "", "the time column: <name> timestamp, or <name> i64 of microseconds")
            .String("columns", "",
                "the other columns, comma-separated: <name> partition, or <name> i64|f64 <min> <max>");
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

template <typename T>
std::optional<T> ParseInteger(std::string_view text) {
    T value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc() || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

std::expected<TSyntheticColumn, std::string> ParseTime(std::string_view text) {
    const auto words = Words(text);
    if (words.size() != 2 || (words[1] != "timestamp" && words[1] != "i64")) {
        return std::unexpected("expected '<name> timestamp' or '<name> i64'");
    }
    return TSyntheticColumn{
        .Name = std::string(words[0]),
        .Kind = words[1] == "timestamp"
            ? TSyntheticColumn::EKind::Timestamp
            : TSyntheticColumn::EKind::Micros,
    };
}

std::expected<TSyntheticColumn, std::string> ParseColumn(std::string_view text) {
    const auto words = Words(text);
    if (words.size() == 2 && words[1] == "partition") {
        return TSyntheticColumn{.Name = std::string(words[0]), .Kind = TSyntheticColumn::EKind::Partition};
    }
    if (words.size() != 4 || (words[1] != "i64" && words[1] != "f64")) {
        return std::unexpected("expected '<name> partition', '<name> i64 <min> <max>' or '<name> f64 <min> <max>'");
    }
    const auto min = ParseInteger<int64_t>(words[2]);
    const auto max = ParseInteger<int64_t>(words[3]);
    if (!min || !max) {
        return std::unexpected(std::format("'{}' is not an integer", min ? words[3] : words[2]));
    }
    if (*min > *max) {
        return std::unexpected("the min is above the max");
    }
    const bool isFloat = words[1] == "f64";
    // Steps within 2^53 are exact in an f64.
    constexpr int64_t floatBound = (int64_t{1} << 53) / TSyntheticColumn::FloatSteps;
    if (isFloat && (*min < -floatBound || *max > floatBound)) {
        return std::unexpected(std::format("an f64 bound must be within -{} .. {}", floatBound, floatBound));
    }
    return TSyntheticColumn{
        .Name = std::string(words[0]),
        .Kind = isFloat
            ? TSyntheticColumn::EKind::Float
            : TSyntheticColumn::EKind::Integer,
        .Min = *min,
        .Max = *max,
    };
}

// Empty is 0, the epoch.
std::expected<int64_t, std::string> ParseStart(std::string_view text, TSyntheticColumn::EKind time) {
    if (text.empty()) {
        return 0;
    }
    if (time == TSyntheticColumn::EKind::Micros) {
        if (const auto micros = ParseInteger<int64_t>(text)) {
            return *micros;
        }
        return std::unexpected("expected an integer of microseconds");
    }
    int64_t micros = 0;
    const qdb_string_view view{reinterpret_cast<const uint8_t*>(text.data()), static_cast<int64_t>(text.size())};
    if (const int32_t status = qdb_try_parse_timestamp(view, &micros); status != 0) {
        return std::unexpected(TimestampInputError(status, text));
    }
    return micros;
}

} // namespace

std::expected<std::shared_ptr<const TSyntheticTable>, NQumir::TError> TSyntheticTable::Load(const std::string& path)
{
    auto fail = [&](const std::string& message) {
        return std::unexpected(NQumir::TError(path + ": " + message));
    };
    auto invalid = [&](std::string_view key, std::string_view value, const std::string& why) {
        return fail(std::format("[synthetic] invalid value '{}' for '{}': {}", value, key, why));
    };
    NUtils::TConfig config(FileSchema());
    // The errors of the reader name the file and the line.
    if (auto loaded = config.LoadFile(path); !loaded) {
        return std::unexpected(NQumir::TError(loaded.error()));
    }
    for (const auto* key : {"rows", "rate", "time"}) {
        if (!config.IsSet("synthetic", key)) {
            return fail(std::format("no value for '{}' in [synthetic]", key));
        }
    }
    const auto& seedText = config.GetString("synthetic", "seed");
    const auto seed = ParseInteger<uint64_t>(seedText);
    if (!seed) {
        return invalid("seed", seedText,
            std::format("expected an integer in 0..{}", std::numeric_limits<uint64_t>::max()));
    }
    const auto& timeText = config.GetString("synthetic", "time");
    const auto time = ParseTime(timeText);
    if (!time) {
        return invalid("time", timeText, time.error());
    }
    const auto& startText = config.GetString("synthetic", "start");
    const auto start = ParseStart(startText, time->Kind);
    if (!start) {
        return invalid("start", startText, start.error());
    }
    auto spec = std::make_shared<TSyntheticSpec>(TSyntheticSpec{
        .Seed = *seed,
        .Partitions = config.GetInt("synthetic", "partitions"),
        .Rows = config.GetInt("synthetic", "rows"),
        .Start = *start,
        .Rate = config.GetInt("synthetic", "rate"),
        .Columns = {*time},
    });
    if (const auto& columns = config.GetString("synthetic", "columns"); !columns.empty()) {
        for (const auto item : std::views::split(std::string_view(columns), ',')) {
            const auto text = NUtils::Trim(std::string_view(item.begin(), item.end()));
            const auto column = ParseColumn(text);
            if (!column) {
                return invalid("columns", text, column.error());
            }
            spec->Columns.push_back(*column);
        }
    }
    for (auto column = spec->Columns.begin(); column != spec->Columns.end(); ++column) {
        if (std::ranges::contains(spec->Columns.begin(), column, column->Name, &TSyntheticColumn::Name)) {
            return fail(std::format("[synthetic] column '{}' appears twice", column->Name));
        }
    }
    if (spec->Rows > 0
        && spec->Start > std::numeric_limits<int64_t>::max() - (spec->Rows - 1) * 1'000'000 / spec->Rate)
    {
        return fail("[synthetic] the event time of the last row is past the i64 range");
    }
    return std::shared_ptr<const TSyntheticTable>(new TSyntheticTable(path, std::move(spec)));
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
    return TSyntheticSource(Path_, Spec_, {}, std::nullopt).Schema(types);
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
