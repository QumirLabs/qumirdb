#include "plan_export.h"

#include <qdb/compiler/query.h>
#include <qdb/exec/planner_helpers.h>
#include <qdb/io/parquet/source.h>
#include <qdb/io/table_files.h>
#include <qdb/io/text/sink.h>
#include <qdb/kernel/finalize.h>
#include <qdb/kernel/query_modules.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>
#include <qdb/plan/ops/source.h>
#include <qdb/scheduler/settings/engine_settings.h>
#include <qdb/lang/sql/parser.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/core/printer.h>

#include <readline/history.h>
#include <readline/readline.h>

#include <sys/resource.h>

#ifdef QDB_CLIENT
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>

#include <qdbc/client.h>

#include <coroio/all.hpp>

#include <algorithm>
#include <charconv>
#include <iterator>
#include <span>
#endif

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using NQdb::NCompiler::ESyntax;
using NQdb::NCompiler::EExplainMode;

struct TFormatSpec {
    std::string Name = "console";
    char Separator = ',';
    bool NoEscape = false;
};

// Format spec grammar:
//   csv                       CSV, no escaping
//   console                   aligned table
//   null                      no output
//   <attrs>format             format with attributes
//
// Attributes (comma-separated inside <>):
//   separator=X               use X as CSV separator
//   escape                    enable CSV quoting/escaping
//
// Examples: <escape>csv   <separator=|>csv   <separator=|,escape>csv
std::expected<TFormatSpec, NQumir::TError> ParseFormat(const std::string& spec) {
    TFormatSpec result;
    bool explicitEscape = false;

    if (spec.starts_with('<')) {
        auto close = spec.find('>');
        if (close == std::string::npos) {
            return std::unexpected(NQumir::TError("unclosed '<' in format spec"));
        }
        std::string attrs = spec.substr(1, close - 1);
        result.Name = spec.substr(close + 1);

        std::istringstream ss(attrs);
        std::string attr;
        while (std::getline(ss, attr, ',')) {
            if (attr == "escape") {
                result.NoEscape = false;
                explicitEscape = true;
            } else if (auto eq = attr.find('='); eq != std::string::npos) {
                std::string key = attr.substr(0, eq);
                std::string val = attr.substr(eq + 1);
                if (key == "separator") {
                    if (val.size() != 1) {
                        return std::unexpected(NQumir::TError("separator must be a single character"));
                    }
                    result.Separator = val[0];
                } else {
                    return std::unexpected(NQumir::TError("unknown format attribute: " + key));
                }
            } else {
                return std::unexpected(NQumir::TError("unknown format attribute: " + attr));
            }
        }
    } else {
        result.Name = spec;
    }

    if (result.Name != "console" && result.Name != "csv" && result.Name != "null") {
        return std::unexpected(NQumir::TError("unknown format: " + result.Name));
    }
    if (result.Name == "csv" && !explicitEscape) {
        result.NoEscape = true;
    }
    return result;
}

NQdb::TSchema SchemaFromType(const NQumir::NAst::TTypePtr& type) {
    auto* structType = static_cast<const NQumir::NAst::TStructType*>(type);
    if (!structType) {
        throw std::logic_error("executor output type must be TStructType");
    }
    NQdb::TSchema schema;
    schema.Columns.reserve(structType->Fields.size());
    for (const auto& [name, fieldType] : structType->Fields) {
        schema.Columns.push_back({.Name = name, .Type = fieldType});
    }
    return schema;
}

std::optional<EExplainMode> ParseExplainMode(std::string_view value) {
    if (value == "text") return EExplainMode::Text;
    if (value == "sexpr" || value == "s-expr") return EExplainMode::Sexpr;
    if (value == "both") return EExplainMode::Both;
    return std::nullopt;
}

struct TCliOptions {
    ESyntax Syntax = ESyntax::Sql;
    // --data; the current directory without it.
    std::optional<std::string> DataDir;
    TFormatSpec Format;
    bool Verbose = false;
    bool Timing = false;
    EExplainMode ExplainMode = EExplainMode::Text;
    NQdb::TEngineSettings Engine;
    // --connect: the qdbd endpoints that run the statements instead of this process.
    std::optional<std::string> Connect;
};

// Wraps the output sink to count the total number of result rows.
class TCountingSink : public NQdb::ISink {
public:
    explicit TCountingSink(NQdb::ISink& inner) : Inner_(inner) {}

    void Write(const NQdb::TRowSet& rowSet) override {
        if (rowSet.Selection) {
            for (int64_t i = 0; i < rowSet.RowCount; ++i) {
                Rows_ += rowSet.Selection[i] != 0;
            }
        } else {
            Rows_ += rowSet.RowCount;
        }
        Inner_.Write(rowSet);
    }
    void Flush() override { Inner_.Flush(); }
    int64_t Rows() const { return Rows_; }

private:
    NQdb::ISink& Inner_;
    int64_t Rows_ = 0;
};

// User + system CPU time consumed by the process across all threads.
std::chrono::duration<double> ProcessCpuTime() {
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) {
        return std::chrono::duration<double>::zero();
    }
    auto seconds = [](const timeval& tv) {
        return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) * 1e-6;
    };
    return std::chrono::duration<double>(seconds(usage.ru_utime) + seconds(usage.ru_stime));
}

std::unique_ptr<NQdb::ISink> MakeSink(const NQdb::TSchema& schema, const TFormatSpec& format) {
    if (format.Name == "csv") {
        return std::make_unique<NQdb::TCsvSink>(schema, std::cout, format.Separator, format.NoEscape);
    }
    if (format.Name == "null") {
        return std::make_unique<NQdb::TNullSink>(schema);
    }
    return std::make_unique<NQdb::TConsoleSink>(schema, std::cout);
}

// The compile phases of --timing, with the same labels for a local and a remote run.
void PrintCompileTimes(double planning, double kernelBuild, std::string_view kernelLabel, double kernel) {
    std::cerr << "Planning: " << planning << " seconds\n"
              << "KernelBuild: " << kernelBuild << " seconds\n"
              << kernelLabel << ": " << kernel << " seconds\n";
}

template <class TDropped>
void PrintReturned(uint64_t rows, double executeSeconds, const TDropped& dropped) {
    std::cerr << "Returned " << rows << " rows in " << executeSeconds << " seconds\n";
    // A query without a dropped row says nothing of them: a Parquet one has none.
    if (dropped.Late > 0) {
        std::cerr << "Dropped " << dropped.Late << " late rows\n";
    }
    if (dropped.LateWindow > 0) {
        std::cerr << "Dropped " << dropped.LateWindow << " late window rows at the windowed aggregate\n";
    }
    if (dropped.Duplicate > 0) {
        std::cerr << "Dropped " << dropped.Duplicate << " duplicate rows\n";
    }
}

int ExecutePlan(
    const NQdb::NCompiler::TPreparedQuery& prepared,
    const TCliOptions& config,
    NQdb::NScheduler::TWorkerPool& workers,
    bool explain,
    std::chrono::steady_clock::time_point planStart)
{
    const auto& plan = prepared.Plan;
    const auto& annotation = prepared.Annotation;
    const auto& planDiagnostics = prepared.Diagnostics;
    auto planElapsed = std::chrono::steady_clock::now() - planStart;

    if (config.Verbose) {
        const auto& late = planDiagnostics.LateMaterialization;
        if (!late.Reason.empty()) {
            std::cerr << "late-materialization: " << late.Reason;
            if (late.Considered) {
                std::cerr << " (limit=" << late.Limit
                    << ", early-columns=" << late.EarlyColumnCount
                    << ", fetch-columns=" << late.FetchColumnCount
                    << ", eager-bytes=" << late.Cost.EagerBytes
                    << ", narrow-bytes=" << late.Cost.NarrowBytes
                    << ", lookup-bytes=" << late.Cost.LookupBytes << ")";
            }
            std::cerr << '\n';
        }
        std::cerr << "========== LOGICAL PLAN ==========\n";
        NQdb::NCompiler::Explain(std::cerr, plan, EExplainMode::Sexpr);
        std::cerr << "\n==================================\n";
    }

    if (explain) {
        NQdb::NCompiler::Explain(std::cout, plan, config.ExplainMode, config.Engine.Scheduler.Join.Table);
        return 0;
    }

    auto* diagnostics = config.Verbose ? &std::cerr : nullptr;
    if (diagnostics) {
        NQdb::PrintRuntimePlan(*diagnostics, plan, config.Engine.Scheduler.Join.Table);
    }

    auto buildStart = std::chrono::steady_clock::now();
    auto lowered = NQdb::NScheduler::LowerPlanToGraph(
        plan, prepared.Types, config.Engine.Scheduler, diagnostics, annotation);
    auto buildElapsed = std::chrono::steady_clock::now() - buildStart;
    const auto backend = config.Engine.Scheduler.Kernel.Backend;
    auto llvmStart = std::chrono::steady_clock::now();
    NQdb::FinalizeKernels(
        lowered.Kernels, lowered.Types, lowered.Annotation, backend, diagnostics,
        config.Engine.Scheduler.Jit.CacheDir, config.Engine.Scheduler.Jit.Perf);
    auto llvmElapsed = std::chrono::steady_clock::now() - llvmStart;

    const auto schema = SchemaFromType(lowered.OutputType);
    const auto sink = MakeSink(schema, config.Format);

    TCountingSink counting(*sink);
    auto start = std::chrono::steady_clock::now();
    auto cpuStart = ProcessCpuTime();
    // `lowered` outlives the timing: freeing the compiled kernels is not execution.
    if (auto run = NQdb::NScheduler::RunPlanIntoSink(
            lowered, counting, config.Engine.Scheduler, workers, diagnostics); !run) {
        std::cerr << run.error().what() << "\n";
        return 1;
    }
    counting.Flush();
    auto elapsed = std::chrono::steady_clock::now() - start;
    auto cpuElapsed = ProcessCpuTime() - cpuStart;
    if (config.Timing) {
        PrintCompileTimes(
            std::chrono::duration<double>(planElapsed).count(),
            std::chrono::duration<double>(buildElapsed).count(),
            backend == NQdb::EKernelBackend::Vm ? "VmPrepare"
                : backend == NQdb::EKernelBackend::Llvm ? "JitLLVM" : "JitTpde",
            std::chrono::duration<double>(llvmElapsed).count());
        std::cerr << "Cpu: " << cpuElapsed.count() << " seconds\n";
    }
    PrintReturned(
        counting.Rows(), std::chrono::duration<double>(elapsed).count(), NQdb::NScheduler::DroppedRows(lowered));
    return 0;
}

int RunQuery(
    ESyntax syntax,
    std::istream& in,
    const TCliOptions& config,
    NQdb::NScheduler::TWorkerPool& workers,
    const std::shared_ptr<const NQdb::NKernel::TModuleBase>& base,
    NQdb::TExternalModuleCatalog& catalog)
{
    auto factory = [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<NQdb::TOperatorPtr, NQumir::TError>
    {
        try {
            const auto path = syntax == ESyntax::Sql
                ? NQdb::TableFilePath(config.DataDir.value_or("."), table, NQdb::TableExtensions)
                : std::string(table);
            return NQumir::MakeIntrusive<NQdb::TSourceOperator>(types, NQdb::OpenTable(path), path);
        } catch (const std::exception& e) {
            return std::unexpected(NQumir::TError(
                "cannot open table '" + std::string(table) + "': " + e.what()));
        }
    };
    NQdb::NCompiler::TQueryCompiler compiler(base, catalog, factory, config.Engine.Optimizer);
    const auto parseStart = std::chrono::steady_clock::now();
    auto query = compiler.Parse(in, syntax);
    if (!query) {
        std::cerr << query.error().ToString() << "\n";
        return 1;
    }
    for (const auto& statement : query->Statements) {
        auto planStart = syntax == ESyntax::Sql
            ? std::chrono::steady_clock::now()
            : parseStart;
        auto prepared = compiler.Prepare(statement, query->Explain);
        if (!prepared) {
            std::cerr << prepared.error().ToString() << "\n";
            return 1;
        }
        if (*prepared) {
            if (int status = ExecutePlan(**prepared, config, workers, query->Explain, planStart)) {
                return status;
            }
        }
    }
    return 0;
}

std::string HistoryPath() {
    const char* home = std::getenv("HOME");
    return home ? std::string(home) + "/.qdb_history" : std::string();
}

// Multi-line statements are kept multi-line in the in-memory history (for proper
// recall), but persisted one escaped line per entry: '\n' -> "\\n", '\' -> "\\\\".
std::string EscapeHistory(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\\') {
            out += "\\\\";
        } else if (c == '\n') {
            out += "\\n";
        } else {
            out += c;
        }
    }
    return out;
}

std::string UnescapeHistory(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char next = s[++i];
            out += (next == 'n') ? '\n' : next;
        } else {
            out += s[i];
        }
    }
    return out;
}

void LoadHistory(const std::string& path) {
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty()) {
            add_history(UnescapeHistory(line).c_str());
        }
    }
}

void SaveHistory(const std::string& path) {
    std::ofstream out(path);
    if (HIST_ENTRY** list = history_list()) {
        for (size_t i = 0; list[i]; ++i) {
            out << EscapeHistory(list[i]->line) << '\n';
        }
    }
}

std::string_view Trim(std::string_view s) {
    auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == ';'; };
    while (!s.empty() && isSpace(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && isSpace(s.back())) {
        s.remove_suffix(1);
    }
    return s;
}

// `\d <table>`: open the table and print its column names and types.
void DescribeTable(std::string_view table, const TCliOptions& config) {
    if (table.empty()) {
        std::cerr << "usage: \\d <table>\n";
        return;
    }
    try {
        const auto path = NQdb::TableFilePath(config.DataDir.value_or("."), table, NQdb::TableExtensions);
        const auto opened = NQdb::OpenTable(path);
        NQumir::NAst::TTypeFactory types;
        // The schema's names view the table, so the table must outlive it.
        const auto schema = opened->Schema(types);
        std::cout << "Table \"" << table << "\" (" << path << ")\n";
        for (const auto& column : schema.Columns) {
            std::cout << "  " << column.Name << "  "
                      << NQumir::NAst::NCore::PrintType(column.Type) << "\n";
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
    }
}

bool HasCompleteSqlStatement(const std::string& text) {
    try {
        std::istringstream in(text);
        NQdb::NSql::TTokenStream tokens(in);
        NQumir::NAst::TToken last{};
        bool any = false;
        while (true) {
            auto token = tokens.Next();
            if (token.IsEof()) {
                break;
            }
            last = std::move(token);
            any = true;
        }
        return any && last.Type == NQumir::NAst::TToken::Operator
            && last.Value.i64 == ';';
    } catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (message.starts_with("unterminated")) {
            return false;
        }
        return text.find(';') != std::string::npos;
    }
}

// Reads SQL statements from readline and runs complete batches terminated by ';' through
// `run(in, config)`; an error does not end the loop.
template <class TRun>
int RunInteractive(TCliOptions config, TRun run)
{
    config.Syntax = ESyntax::Sql;
    const std::string historyPath = HistoryPath();
    if (!historyPath.empty()) {
        LoadHistory(historyPath);
    }

    // Strip trailing newlines but keep the statement multi-line for recall.
    auto trim = [](std::string buffer) {
        while (!buffer.empty() && (buffer.back() == '\n' || buffer.back() == '\r')) {
            buffer.pop_back();
        }
        return buffer;
    };

    std::string buffer;
    while (true) {
        char* line = readline(buffer.empty() ? "qdb> " : "  ..> ");
        if (!line) {
            std::cout << "\n";
            break;
        }
        std::string input(line);
        std::free(line);

        if (buffer.empty()) {
            if (input == "exit" || input == "quit" || input == ".quit") {
                break;
            }
            if (input.empty()) {
                continue;
            }
            if (input.starts_with("\\d")) {
                if (config.Connect) {
                    std::cerr << "\\d cannot be used with --connect\n";
                } else {
                    DescribeTable(Trim(std::string_view(input).substr(2)), config);
                }
                continue;
            }
            if (input.starts_with("\\explain")) {
                auto arg = Trim(std::string_view(input).substr(8));
                if (arg.empty()) {
                    std::cerr << "usage: \\explain <text|sexpr|both>\n";
                } else if (auto mode = ParseExplainMode(arg)) {
                    // qdbd explains as text only.
                    if (config.Connect && *mode != EExplainMode::Text) {
                        std::cerr << "\\explain " << arg << " cannot be used with --connect\n";
                    } else {
                        config.ExplainMode = *mode;
                    }
                } else {
                    std::cerr << "unknown explain mode '" << arg
                              << "' (text|sexpr|both)\n";
                }
                continue;
            }
        }

        buffer += input;
        buffer += '\n';
        if (!HasCompleteSqlStatement(buffer)) {
            continue;
        }

        add_history(trim(buffer).c_str());
        if (!historyPath.empty()) {
            SaveHistory(historyPath);
        }
        try {
            std::istringstream in(buffer);
            run(in, config);
        } catch (const std::exception& e) {
            std::cerr << e.what() << "\n";
        }
        buffer.clear();
    }
    return 0;
}

// Runs the statements of `queryFile`, or of the prompt without one, through `run(in, config)`.
template <class TRun>
int RunInput(const std::string& queryFile, const TCliOptions& config, TRun run) {
    if (queryFile.empty()) {
        return RunInteractive(config, run);
    }
    std::ifstream ifs(queryFile);
    if (!ifs) {
        std::cerr << "Cannot open query file: " << queryFile << "\n";
        return 1;
    }
    return run(ifs, config);
}

#ifdef QDB_CLIENT
using NQdb::NClient::EType;
using TLoop = NNet::TLoop<NNet::TDefaultPoller>;

// "host:port[,host:port...]"; the port follows the last ':', so an IPv6 host is [::1] or ::1.
std::optional<std::vector<NQdb::NClient::TEndpoint>> ParseEndpoints(std::string_view text) {
    std::vector<NQdb::NClient::TEndpoint> endpoints;
    while (true) {
        const auto item = text.substr(0, text.find(','));
        const auto colon = item.rfind(':');
        if (colon == std::string_view::npos || colon == 0) {
            return std::nullopt;
        }
        const auto digits = item.substr(colon + 1);
        uint16_t port = 0;
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), port);
        if (ec != std::errc() || end != digits.data() + digits.size() || port == 0) {
            return std::nullopt;
        }
        auto host = item.substr(0, colon);
        if (host.size() > 2 && host.front() == '[' && host.back() == ']') {
            host = host.substr(1, host.size() - 2);
        }
        endpoints.push_back({.Host = std::string(host), .Port = port});
        if (item.size() == text.size()) {
            return endpoints;
        }
        text.remove_prefix(item.size() + 1);
    }
}

// The sinks' view of a qdbc column: a qumir type with the column's TValueType, and the reader of
// its fixed-width values. A DECIMAL keeps its storage width and scale, all that the sinks read.
struct TSinkColumn {
    NQumir::NAst::TTypePtr Type = nullptr;
    const void* (*Values)(const NQdb::NClient::TColumn&) = nullptr;
};

template <class T>
const void* ValuesOf(const NQdb::NClient::TColumn& column) {
    return column.Values<T>().data();
}

TSinkColumn SinkColumn(NQumir::NAst::TTypeFactory& types, const NQdb::NClient::TColumnType& column) {
    using namespace NQumir::NAst;
    switch (column.Type) {
        case EType::Bool:
            return {types.Make<TBoolType>()};
        case EType::Int8:
            return {types.MakeInteger(TIntegerType::I8), ValuesOf<int8_t>};
        case EType::Int16:
            return {types.MakeInteger(TIntegerType::I16), ValuesOf<int16_t>};
        case EType::Int32:
            return {types.MakeInteger(TIntegerType::I32), ValuesOf<int32_t>};
        case EType::Int64:
            return {types.MakeInteger(TIntegerType::I64), ValuesOf<int64_t>};
        case EType::Int128:
            return {types.MakeInteger(TIntegerType::I128), ValuesOf<__int128>};
        case EType::UInt8:
            return {types.MakeInteger(TIntegerType::U8), ValuesOf<uint8_t>};
        case EType::UInt16:
            return {types.MakeInteger(TIntegerType::U16), ValuesOf<uint16_t>};
        case EType::UInt32:
            return {types.MakeInteger(TIntegerType::U32), ValuesOf<uint32_t>};
        case EType::UInt64:
            return {types.MakeInteger(TIntegerType::U64), ValuesOf<uint64_t>};
        case EType::UInt128:
            return {types.MakeInteger(TIntegerType::U128), ValuesOf<unsigned __int128>};
        case EType::Float32:
            return {types.MakeFloat(TFloatType::F32), ValuesOf<float>};
        case EType::Float64:
            return {types.MakeFloat(TFloatType::F64), ValuesOf<double>};
        case EType::Decimal64:
            return {
                NQdb::MakeDecimalType(types, {.Precision = NQdb::MaxDecimal64Precision, .Scale = column.Scale}),
                ValuesOf<int64_t>};
        case EType::Decimal128:
            return {
                NQdb::MakeDecimalType(types, {.Precision = NQdb::MaxDecimalPrecision, .Scale = column.Scale}),
                ValuesOf<__int128>};
        case EType::Date:
            return {NQdb::MakeDateType(types), ValuesOf<int32_t>};
        case EType::Timestamp:
            return {NQdb::MakeTimestampType(types), ValuesOf<int64_t>};
        case EType::Interval:
            return {NQdb::MakeIntervalType(types), ValuesOf<int64_t>};
        case EType::String:
        case EType::Unknown:
            // An Unknown column holds the server's text, "?".
            return {types.Make<TStringType>()};
    }
    throw std::logic_error("unknown qdbc column type");
}

// Writes a qdbc batch to a sink: fixed-width values in place; bools, NULLs and strings copied
// into the engine's layouts (bitmaps, int64 offsets).
void WriteBatch(const NQdb::NClient::TBatch& batch, std::span<const TSinkColumn> sinkColumns, NQdb::ISink& sink) {
    const size_t rows = batch.RowCount();
    const size_t count = batch.Columns().size();
    std::vector<NQdb::TColumn> columns(count);
    std::vector<std::vector<uint8_t>> bools(count);
    std::vector<std::vector<uint8_t>> masks(count);
    std::vector<std::vector<int64_t>> offsets(count);
    std::vector<std::string> chars(count);
    for (size_t c = 0; c < count; ++c) {
        const auto& column = batch.Column(c);
        const auto type = column.Info().Type.Type;
        auto& out = columns[c];
        if (type == EType::String || type == EType::Unknown) {
            offsets[c].push_back(0);
            for (size_t row = 0; row < rows; ++row) {
                chars[c] += column.String(row);
                offsets[c].push_back(static_cast<int64_t>(chars[c].size()));
            }
            out.Data = chars[c].data();
            out.Offsets = offsets[c].data();
            out.OffsetWidth = sizeof(int64_t);
        } else if (type == EType::Bool) {
            const auto values = column.Values<uint8_t>();
            bools[c].assign((rows + 7) / 8, 0);
            for (size_t row = 0; row < rows; ++row) {
                bools[c][row / 8] |= static_cast<uint8_t>(values[row] << (row % 8));
            }
            out.Data = reinterpret_cast<char*>(bools[c].data());
        } else {
            // The sinks only read the values.
            out.Data = const_cast<char*>(static_cast<const char*>(sinkColumns[c].Values(column)));
        }
        if (column.Info().Type.Nullable) {
            masks[c].assign((rows + 7) / 8, 0);
            for (size_t row = 0; row < rows; ++row) {
                masks[c][row / 8] |= static_cast<uint8_t>(!column.IsNull(row) << (row % 8));
            }
            out.Mask = masks[c].data();
        }
    }
    NQdb::TRowSet rowSet{
        .ColumnCount = static_cast<int64_t>(count),
        .RowCount = static_cast<int64_t>(rows),
        .Columns = columns.data(),
        .Selection = nullptr,
        .Hash = nullptr,
        .Destroy = nullptr,
        .Private = nullptr,
        .RefCount = 1,
    };
    sink.Write(rowSet);
}

// Steps the loop on this thread until `future` is done; qdbc's sync layer will replace it.
template <class T>
T Await(TLoop& loop, NNet::TFuture<T> future) {
    while (!future.done()) {
        loop.Step();
    }
    return future.await_resume();
}

// Whether `text` has no token, as an empty or comment-only input, which runs nothing locally.
bool IsBlank(const std::string& text) {
    std::istringstream in(text);
    NQdb::NSql::TTokenStream tokens(in);
    try {
        return tokens.Next().IsEof();
    } catch (const std::runtime_error&) {
        // qdbd reports the lexer error.
        return false;
    }
}

// Runs the statement of `in` on qdbd and prints its answer as a local run does; 1 on an error.
int RunRemote(NQdb::NClient::TClient& client, TLoop& loop, std::istream& in, const TCliOptions& config) {
    using namespace NQdb::NClient;
    const auto fail = [](const TError& error) {
        std::cerr << ToString(error) << "\n";
        return 1;
    };
    std::string sql(std::istreambuf_iterator<char>(in), {});
    if (IsBlank(sql)) {
        return 0;
    }
    auto query = Await(loop, client.Query(std::move(sql)));
    if (!query) {
        return fail(query.error());
    }
    auto event = Await(loop, query->Next());
    if (!event) {
        return fail(event.error());
    }
    if (!std::holds_alternative<TStart>(*event)) {
        std::cerr << "the answer of qdbd does not begin with its columns\n";
        return 1;
    }
    // The sink schema's names view the columns of `start`.
    const auto start = std::get<TStart>(std::move(*event));
    NQumir::NAst::TTypeFactory types;
    NQdb::TSchema schema;
    std::vector<TSinkColumn> columns;
    for (const auto& column : start.Columns) {
        auto sinkColumn = SinkColumn(types, column.Type);
        if (column.Type.Nullable) {
            sinkColumn.Type = NQdb::MakeNullableType(types, sinkColumn.Type);
        }
        schema.Columns.push_back({.Name = column.Name, .Type = sinkColumn.Type});
        columns.push_back(sinkColumn);
    }
    const auto sink = MakeSink(schema, config.Format);
    while (true) {
        event = Await(loop, query->Next());
        if (!event) {
            return fail(event.error());
        }
        if (const auto* batch = std::get_if<TBatch>(&*event)) {
            if (start.Executed) {
                WriteBatch(*batch, columns, *sink);
            } else {
                // EXPLAIN: the plan text, a row per line.
                for (size_t row = 0; row < batch->RowCount(); ++row) {
                    std::cout << batch->Column(0).String(row) << "\n";
                }
            }
            // An endless query prints as it goes.
            std::cout.flush();
            continue;
        }
        if (!start.Executed) {
            return 0;
        }
        const auto& end = std::get<TEnd>(*event);
        sink->Flush();
        if (config.Timing) {
            PrintCompileTimes(start.PlanningSeconds, start.KernelBuildSeconds, "JitLLVM", start.JitLLVMSeconds);
        }
        PrintReturned(end.Rows, end.ExecuteSeconds, end.Dropped);
        return 0;
    }
}

// The setting of the local engine that a run on qdbd cannot take, if one is given.
std::optional<std::string_view> LocalOnlyOption(const TCliOptions& config, bool engineSettings) {
    if (config.DataDir) {
        return "--data";
    }
    if (engineSettings) {
        return "--config or --section:key=value";
    }
    if (config.Verbose) {
        return "--verbose";
    }
    if (config.Syntax != ESyntax::Sql) {
        return "--sexpr";
    }
    if (config.ExplainMode != EExplainMode::Text) {
        return "--explain-mode sexpr|both";
    }
    return std::nullopt;
}

// The statements of `queryFile`, or of the prompt without one, run on qdbd through qdbc.
int RunConnected(const std::string& queryFile, const TCliOptions& config, bool engineSettings) {
    if (const auto option = LocalOnlyOption(config, engineSettings)) {
        std::cerr << *option << " cannot be used with --connect\n";
        return 1;
    }
    auto endpoints = ParseEndpoints(*config.Connect);
    if (!endpoints) {
        std::cerr << "Invalid --connect endpoints '" << *config.Connect << "' (host:port[,host:port...])\n";
        return 1;
    }
    // Ignores SIGPIPE, as qdbd does.
    NNet::TInitializer init;
    TLoop loop;
    NQdb::NClient::TClient client(loop.Poller(), {.Endpoints = std::move(*endpoints)});
    try {
        return RunInput(queryFile, config, [&](std::istream& in, const TCliOptions& current) {
            return RunRemote(client, loop, in, current);
        });
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
#endif

void PrintHelp() {
    std::cout <<
        "qdb [options] [--section:key=value ...]\n"
        "Options:\n"
        "  -i <file>                    Input query file; without it, interactive mode\n"
        "  --sexpr                      Input is an s-expression plan\n"
        "  --sql                        Input is SQL (default)\n"
        "  --data <dir>                 Directory of <table>.parquet and <table>.synthetic files for SQL (default: .)\n"
#ifdef QDB_CLIENT
        "  --connect <host:port>[,...]  Run the statements on qdbd, at the first endpoint that connects\n"
        "                               (not with --data, --config, --section:key=value, --verbose,\n"
        "                               --sexpr, --explain-mode sexpr|both, --plan-export or \\d)\n"
#endif
        "  --format <spec>              Output format (default: console)\n"
        "    console                    Aligned table (PostgreSQL style)\n"
        "    csv                        CSV without escaping\n"
        "    <escape>csv                CSV with quoting/escaping\n"
        "    <separator=X>csv           CSV with custom separator X\n"
        "    null                       Consume rows without output\n"
        "  --explain-mode <mode>        explain output: text (default), sexpr, both\n"
        "  --verbose                    Print the logical and runtime plans and the effective settings\n"
        "  --timing                     Print per-phase timings (planning, kernel build, JIT LLVM or VM, CPU)\n"
        "  --config <path>              Ini file with engine settings\n"
        "  --help|-h                    Show this help message\n"
        "  --version|-v                 Show version information\n"
        "  --plan-export                Plan/runtime bundle export mode for the web UI\n"
        "                               (--stdin-json --stdout-json [--cache <dir>])\n"
        "\n"
        "Without -i, qdb starts an interactive SQL prompt (statements end with ';').\n"
        "  \\d [table]                   Describe a table\n"
        "  \\explain <text|sexpr|both>   Set the explain output format\n"
        "\n"
        "Engine settings come from, in order, the built-in defaults, the file\n"
        "$XDG_CONFIG_HOME/qdb/qdb.ini (else ~/.config/qdb/qdb.ini) if it exists,\n"
        "--config <path>, and --section:key=value arguments. An ini file lists the keys\n"
        "under [section] headers as 'key = value'; '#' and ';' start comments. An unknown\n"
        "section or key and a bad value are errors.\n"
        "\n"
        "Settings (--section:key=<value>):\n"
        << NQdb::EngineConfigSchema().Help();
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--plan-export")) {
#ifdef QDB_CLIENT
            const auto connect = [](std::string_view arg) {
                return arg == "--connect";
            };
            if (std::ranges::any_of(std::span(argv + 1, static_cast<size_t>(argc - 1)), connect)) {
                std::cerr << "--plan-export cannot be used with --connect\n";
                return 1;
            }
#endif
            return NQdb::RunPlanExport(argc, argv);
        }
    }

    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    // The statements of this process share the scheduler's threads; joined when main returns.
    NQdb::NScheduler::TWorkerPool workers;

    TCliOptions config;
    NQdb::TExternalModuleCatalog catalog;
    std::string queryFile;
    std::optional<std::string> configPath;
    std::vector<std::string> overrides;

    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "-i")) {
            if (i + 1 >= argc) {
                std::cerr << "-i requires a filename argument\n";
                return 1;
            }
            queryFile = argv[++i];
        } else if (!std::strcmp(argv[i], "--sexpr")) {
            config.Syntax = ESyntax::Sexpr;
        } else if (!std::strcmp(argv[i], "--sql")) {
            config.Syntax = ESyntax::Sql;
        } else if (!std::strcmp(argv[i], "--explain-mode")) {
            if (i + 1 >= argc) {
                std::cerr << "--explain-mode requires an argument\n";
                return 1;
            }
            auto mode = ParseExplainMode(argv[++i]);
            if (!mode) {
                std::cerr << "Invalid explain mode (text|sexpr|both)\n";
                return 1;
            }
            config.ExplainMode = *mode;
        } else if (!std::strcmp(argv[i], "--data")) {
            if (i + 1 >= argc) {
                std::cerr << "--data requires a directory argument\n";
                return 1;
            }
            config.DataDir = argv[++i];
#ifdef QDB_CLIENT
        } else if (!std::strcmp(argv[i], "--connect")) {
            if (i + 1 >= argc) {
                std::cerr << "--connect requires host:port[,host:port...]\n";
                return 1;
            }
            config.Connect = argv[++i];
#endif
        } else if (!std::strcmp(argv[i], "--format")) {
            if (i + 1 >= argc) {
                std::cerr << "--format requires an argument\n";
                return 1;
            }
            auto format = ParseFormat(argv[++i]);
            if (!format) {
                std::cerr << "Invalid format spec: " << format.error().what() << "\n";
                return 1;
            }
            config.Format = std::move(*format);
        } else if (!std::strcmp(argv[i], "--config")) {
            if (i + 1 >= argc) {
                std::cerr << "--config requires a path\n";
                return 1;
            }
            configPath = argv[++i];
        } else if (NQdb::NUtils::IsConfigOverride(argv[i])) {
            overrides.emplace_back(argv[i] + 2);
        } else if (!std::strcmp(argv[i], "--verbose")) {
            config.Verbose = true;
        } else if (!std::strcmp(argv[i], "--timing")) {
            config.Timing = true;
        } else if (!std::strcmp(argv[i], "--help") || !std::strcmp(argv[i], "-h")) {
            PrintHelp();
            return 0;
        } else if (!std::strcmp(argv[i], "--version") || !std::strcmp(argv[i], "-v")) {
            std::cout << QDB_VERSION_STRING << "\n";
            return 0;
        } else {
            std::cerr << "Unknown option: " << argv[i] << "\n";
            return 1;
        }
    }

#ifdef QDB_CLIENT
    if (config.Connect) {
        return RunConnected(queryFile, config, configPath.has_value() || !overrides.empty());
    }
#endif
    NQdb::NUtils::TConfig engineConfig(NQdb::EngineConfigSchema());
    if (auto loaded = NQdb::LoadEngineConfig(engineConfig, NQdb::NUtils::DefaultConfigPath(), configPath, overrides); !loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }
    NQdb::ApplyEngineConfig(engineConfig, config.Engine);
    NQdb::SetArrowMemoryPool(config.Engine.Scheduler.Scheduler.MemoryAllocator);
    if (config.Verbose) {
        std::cerr << "========== SETTINGS ==========\n" << engineConfig.Dump()
            << "==============================\n";
    }

    try {
        const auto base = std::make_shared<const NQdb::NKernel::TModuleBase>();
        return RunInput(queryFile, config, [&](std::istream& in, const TCliOptions& current) {
            return RunQuery(current.Syntax, in, current, workers, base, catalog);
        });
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
