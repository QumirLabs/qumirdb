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

#include <fcntl.h>
#include <poll.h>
#include <sys/resource.h>
#include <unistd.h>

#ifdef QDB_CLIENT
#include <qdbc/client.h>

#include <coroio/all.hpp>

#include <algorithm>
#include <charconv>
#include <iterator>
#include <span>
#include <system_error>
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stop_token>
#include <streambuf>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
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
    // --plan-width: the workers qdbd plans for; only with --connect.
    std::optional<size_t> PlanWidth;
};

int64_t SelectedRows(const NQdb::TRowSet& rowSet) {
    if (!rowSet.Selection) {
        return rowSet.RowCount;
    }
    int64_t rows = 0;
    for (int64_t i = 0; i < rowSet.RowCount; ++i) {
        rows += rowSet.Selection[i] != 0;
    }
    return rows;
}

// Set by SIGINT along with a byte to InterruptPipe, so that the run's output and its status line stop
// at once. A store to a lock-free atomic is async-signal-safe.
std::atomic<bool> RunInterrupted = false;
static_assert(std::atomic<bool>::is_always_lock_free);

// While a statement runs, a status line on the terminal of stdout shows a spinner and the seconds
// since the statement began. Rows print under a TPrintGuard; Stop() erases the status for good, so
// call it before the statement's last output.
class TSpinner {
public:
    // Erases the status, so that rows print from the start of its line, and holds the next frame
    // back until std::cout has flushed them: that frame comes below the rows. A sink takes it under
    // its own lock; the status thread takes no other lock.
    class TPrintGuard {
    public:
        explicit TPrintGuard(TSpinner& spinner)
            : Lock_(spinner.Mutex_)
        {
            spinner.Erase();
        }

        ~TPrintGuard() {
            std::cout.flush();
        }

    private:
        std::lock_guard<std::mutex> Lock_;
    };

    // Diagnostics on stderr would share its line, so a run that prints them shows no status.
    explicit TSpinner(const TCliOptions& config) {
        const auto& engine = config.Engine;
        if (!isatty(STDOUT_FILENO) || config.Verbose || engine.Optimizer.DumpPasses
            || engine.Scheduler.Instrumentation.Output)
        {
            return;
        }
        Thread_ = std::thread([this] { Spin(); });
    }

    ~TSpinner() {
        Stop();
    }

    TSpinner(const TSpinner&) = delete;
    TSpinner& operator=(const TSpinner&) = delete;

    void Stop() {
        if (!Thread_.joinable()) {
            return;
        }
        {
            std::lock_guard lock(Mutex_);
            Stopped_ = true;
        }
        Wake_.notify_one();
        Thread_.join();
    }

private:
    void Spin() {
        constexpr std::string_view glyphs = "|/-\\";
        const auto stopped = [this] { return Stopped_; };
        std::unique_lock lock(Mutex_);
        // A fast statement shows nothing.
        if (Wake_.wait_for(lock, std::chrono::milliseconds(300), stopped)) {
            return;
        }
        // No frame after a Ctrl-C: the next one would wipe the terminal's ^C echo, which shows the
        // user that the press was seen.
        for (size_t frame = 0; !RunInterrupted; ++frame) {
            const auto tenths = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - Start_).count() / 100;
            Write(std::format("\r{} {}.{} s", glyphs[frame % glyphs.size()], tenths / 10, tenths % 10));
            Drawn_ = true;
            if (Wake_.wait_for(lock, std::chrono::milliseconds(100), stopped)) {
                break;
            }
        }
        Wake_.wait(lock, stopped);
        Erase();
    }

    // Under Mutex_.
    void Erase() {
        if (Drawn_) {
            Write("\r\033[K");
            Drawn_ = false;
        }
    }

    // Past std::cout, which drops what it gets after a SIGINT: the erase must still reach the terminal.
    static void Write(std::string_view text) {
        [[maybe_unused]] const auto written = write(STDOUT_FILENO, text.data(), text.size());
    }

    const std::chrono::steady_clock::time_point Start_ = std::chrono::steady_clock::now();
    std::mutex Mutex_;
    std::condition_variable Wake_;
    bool Stopped_ = false;
    bool Drawn_ = false;
    std::thread Thread_;
};

// Wraps the output sink to count the total number of result rows.
class TCountingSink : public NQdb::ISink {
public:
    explicit TCountingSink(NQdb::ISink& inner)
        : Inner_(inner)
    {}

    void Write(const NQdb::TRowSet& rowSet) override {
        Rows_ += SelectedRows(rowSet);
        Inner_.Write(rowSet);
    }
    void Flush() override { Inner_.Flush(); }
    int64_t Rows() const { return Rows_; }

private:
    NQdb::ISink& Inner_;
    int64_t Rows_ = 0;
};

// How long the output sink buffers rows after the first one: the console takes its column
// widths from this sample.
constexpr std::chrono::seconds FirstBlockDelay{1};

// Buffers rows for FirstBlockDelay from the first row and prints them then, also while no
// row comes. After that every write prints its rows at once, so an endless answer prints as it
// goes. Its own thread prints the first block, so writes and flushes take its lock.
class TPacedSink : public NQdb::ISink {
public:
    // Without `firstBlock`, for a sink that prints on every write, it prints at once from the start.
    TPacedSink(std::unique_ptr<NQdb::ISink> inner, TSpinner& spinner, bool firstBlock)
        : Inner_(std::move(inner))
        , Spinner_(spinner)
        , PassThrough_(!firstBlock)
    {}

    ~TPacedSink() override {
        {
            std::lock_guard lock(Mutex_);
            Stopped_ = true;
        }
        Wake_.notify_one();
        if (Thread_.joinable()) {
            Thread_.join();
        }
    }

    void Write(const NQdb::TRowSet& rowSet) override {
        std::lock_guard lock(Mutex_);
        if (PassThrough_) {
            const TSpinner::TPrintGuard print(Spinner_);
            Inner_->Write(rowSet);
            Inner_->Flush();
            return;
        }
        Inner_->Write(rowSet);
        if (!Thread_.joinable() && SelectedRows(rowSet) > 0) {
            Thread_ = std::thread([this] { WaitFirstBlock(); });
        }
    }

    void Flush() override {
        std::lock_guard lock(Mutex_);
        Inner_->Flush();
    }

private:
    void WaitFirstBlock() {
        std::unique_lock lock(Mutex_);
        if (!Wake_.wait_for(lock, FirstBlockDelay, [this] { return Stopped_; })) {
            const TSpinner::TPrintGuard print(Spinner_);
            Inner_->Flush();
            PassThrough_ = true;
        }
    }

    const std::unique_ptr<NQdb::ISink> Inner_;
    TSpinner& Spinner_;
    std::mutex Mutex_;
    std::condition_variable Wake_;
    bool Stopped_ = false;
    bool PassThrough_ = false;
    std::thread Thread_;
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

// A status frame starts with '\r', so each print of rows must end a line, as those of the console
// and csv sinks do; the null sink prints nothing and leaves the status alone.
std::unique_ptr<NQdb::ISink> MakeSink(const NQdb::TSchema& schema, const TFormatSpec& format, TSpinner& spinner) {
    if (format.Name == "csv") {
        return std::make_unique<TPacedSink>(
            std::make_unique<NQdb::TCsvSink>(schema, std::cout, format.Separator, format.NoEscape), spinner, false);
    }
    if (format.Name == "null") {
        return std::make_unique<NQdb::TNullSink>(schema);
    }
    return std::make_unique<TPacedSink>(std::make_unique<NQdb::TConsoleSink>(schema, std::cout), spinner, true);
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

// The pipe {read, write} that SIGINT writes to while a statement runs: all that a signal handler may
// touch. Both ends are non-blocking, so the handler never waits and a drain stops when it is empty.
int InterruptPipe[2] = {-1, -1};

// False when the process has no descriptor left.
bool MakeInterruptPipe() {
    if (pipe(InterruptPipe) != 0) {
        return false;
    }
    for (int fd : InterruptPipe) {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return true;
}

// Async-signal-safe; a full pipe holds an interrupt already.
void WriteInterrupt() {
    const int error = errno;
    const char byte = 0;
    [[maybe_unused]] const auto written = write(InterruptPipe[1], &byte, 1);
    errno = error;
}

// Stdout of a run: drops what the run writes after a SIGINT. A sink that prints a long answer to a
// slow terminal then ends at memory speed and frees its lock, so the run sees the interrupt; only the
// stdio buffer in flight still prints.
class TInterruptibleStdout : public std::streambuf {
public:
    TInterruptibleStdout()
        : Stdout_(std::cout.rdbuf(this))
    {}

    ~TInterruptibleStdout() override {
        std::cout.rdbuf(Stdout_);
    }

protected:
    int_type overflow(int_type c) override {
        if (RunInterrupted || traits_type::eq_int_type(c, traits_type::eof())) {
            return traits_type::not_eof(c);
        }
        return Stdout_->sputc(traits_type::to_char_type(c));
    }

    std::streamsize xsputn(const char* data, std::streamsize size) override {
        return RunInterrupted ? size : Stdout_->sputn(data, size);
    }

    int sync() override {
        return Stdout_->pubsync();
    }

private:
    std::streambuf* Stdout_;
};

// While it lives, SIGINT stops the output and writes to the interrupt pipe instead of ending the
// process. Outside it SIGINT keeps its previous action: the default with -i, the one that clears the
// line at the prompt.
class TInterruptScope {
public:
    TInterruptScope() {
        // A SIGINT that came after the previous run must not interrupt this one.
        RunInterrupted = false;
        char bytes[64];
        while (read(InterruptPipe[0], bytes, sizeof(bytes)) > 0) {
        }
        sigaction(SIGINT, nullptr, &Previous_);
        // An ignored SIGINT stays ignored, as readline leaves it at the prompt.
        if (Previous_.sa_handler == SIG_IGN) {
            return;
        }
        struct sigaction action {};
        action.sa_handler = [](int) {
            RunInterrupted = true;
            WriteInterrupt();
        };
        // The reads and writes that the handler interrupts in other threads restart instead of
        // failing with EINTR.
        action.sa_flags = SA_RESTART;
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, nullptr);
    }

    ~TInterruptScope() {
        sigaction(SIGINT, &Previous_, nullptr);
    }

    TInterruptScope(const TInterruptScope&) = delete;
    TInterruptScope& operator=(const TInterruptScope&) = delete;

private:
    struct sigaction Previous_ {};
    TInterruptibleStdout Stdout_;
};

// A stop request on SIGINT while it lives. Its thread waits for the interrupt pipe, as a signal
// handler cannot cancel a scheduler.
class TInterruptStop {
public:
    TInterruptStop()
        : Thread_([this] {
            pollfd readEnd{.fd = InterruptPipe[0], .events = POLLIN, .revents = 0};
            while (poll(&readEnd, 1, -1) < 0 && errno == EINTR) {
            }
            Stop_.request_stop();
        })
    {}

    ~TInterruptStop() {
        // Wakes the thread when no SIGINT came; the next scope drains the byte.
        WriteInterrupt();
        Thread_.join();
    }

    std::stop_token Token() const {
        return Stop_.get_token();
    }

private:
    TInterruptScope Scope_;
    std::stop_source Stop_;
    std::thread Thread_;
};

int ExecutePlan(
    const NQdb::NCompiler::TPreparedQuery& prepared,
    const TCliOptions& config,
    NQdb::NScheduler::TWorkerPool& workers,
    bool explain,
    std::chrono::steady_clock::time_point planStart,
    TSpinner& spinner,
    std::stop_token stop)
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
        spinner.Stop();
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
    auto jitStart = std::chrono::steady_clock::now();
    NQdb::FinalizeKernels(
        lowered.Kernels, lowered.Types, lowered.Annotation, backend, diagnostics,
        config.Engine.Scheduler.Jit.CacheDir, config.Engine.Scheduler.Jit.Perf);
    auto jitElapsed = std::chrono::steady_clock::now() - jitStart;

    const auto schema = SchemaFromType(lowered.OutputType);
    const auto sink = MakeSink(schema, config.Format, spinner);

    TCountingSink counting(*sink);
    auto start = std::chrono::steady_clock::now();
    auto cpuStart = ProcessCpuTime();
    // `lowered` outlives the timing: freeing the compiled kernels is not execution.
    if (auto run = NQdb::NScheduler::RunPlanIntoSink(
            lowered, counting, config.Engine.Scheduler, workers, diagnostics, stop); !run) {
        spinner.Stop();
        std::cerr << run.error().what() << "\n";
        return 1;
    }
    spinner.Stop();
    counting.Flush();
    // A SIGINT as the run ended dropped the rest of its answer.
    if (RunInterrupted) {
        std::cerr << "scheduler cancelled\n";
        return 1;
    }
    auto elapsed = std::chrono::steady_clock::now() - start;
    auto cpuElapsed = ProcessCpuTime() - cpuStart;
    if (config.Timing) {
        PrintCompileTimes(
            std::chrono::duration<double>(planElapsed).count(),
            std::chrono::duration<double>(buildElapsed).count(),
            backend == NQdb::EKernelBackend::Vm ? "VmPrepare" : "Jit",
            std::chrono::duration<double>(jitElapsed).count());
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
    NQdb::TExternalModuleCatalog& catalog,
    std::stop_token stop)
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
        TSpinner spinner(config);
        auto prepared = compiler.Prepare(statement, query->Explain);
        if (!prepared) {
            spinner.Stop();
            std::cerr << prepared.error().ToString() << "\n";
            return 1;
        }
        if (*prepared) {
            if (int status = ExecutePlan(**prepared, config, workers, query->Explain, planStart, spinner, stop)) {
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

// Set by SIGINT at the prompt. readline catches the signal, echoes ^C, restores the terminal and then
// raises it again for the action that it replaced, which sets this flag for ClearInterruptedLine.
std::atomic<bool> PromptInterrupted = false;

// Set once ClearInterruptedLine has cleared the line, so that the loop drops the statement's lines too.
bool PromptCleared = false;

// readline calls it in normal context, not in a signal handler, when a signal has interrupted its
// read: after a Ctrl-C it clears the typed line and shows a fresh prompt.
int ClearInterruptedLine() {
    if (!PromptInterrupted.exchange(false)) {
        return 0;
    }
    PromptCleared = true;
    // Back to the end of the history, as a new readline() call starts: this also drops the line
    // saved when Up began to browse it. At the end there is no saved line, and the call would ring.
    if (where_history() != history_length) {
        rl_end_of_history(0, 0);
    }
    rl_replace_line("", 1);
    rl_set_prompt("qdb> ");
    rl_crlf();
    rl_on_new_line();
    rl_redisplay();
    return 0;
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

    // At the prompt SIGINT clears the typed lines instead of ending qdb; an ignored one stays ignored.
    // A statement's TInterruptScope takes SIGINT over while the statement runs.
    struct sigaction previous {};
    sigaction(SIGINT, nullptr, &previous);
    if (previous.sa_handler != SIG_IGN) {
        struct sigaction action {};
        action.sa_handler = [](int) {
            PromptInterrupted = true;
        };
        action.sa_flags = SA_RESTART;
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, nullptr);
        rl_signal_event_hook = ClearInterruptedLine;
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
        // A Ctrl-C between statements leaves no line to clear.
        PromptInterrupted = false;
        char* line = readline(buffer.empty() ? "qdb> " : "  ..> ");
        if (std::exchange(PromptCleared, false)) {
            buffer.clear();
        }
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
            if (input.starts_with("\\i")) {
                const std::string path(Trim(std::string_view(input).substr(2)));
                if (path.empty()) {
                    std::cerr << "usage: \\i <file>\n";
                    continue;
                }
                std::ifstream file(path);
                if (!file) {
                    std::cerr << "\\i: cannot open '" << path << "': " << std::strerror(errno) << "\n";
                    continue;
                }
                try {
                    run(file, config);
                } catch (const std::exception& e) {
                    std::cerr << e.what() << "\n";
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

// Thrown by Await on a SIGINT. The unwinding drops the pending future and the query, which closes the
// query's connection, so qdbd cancels the query.
struct TInterrupted {};

// The SIGINTs of one --connect run: its scope, and one wait for the interrupt pipe on the loop. A
// failure of either is an error, never an interrupt.
class TRemoteInterrupt {
public:
    explicit TRemoteInterrupt(NNet::TPollerBase& poller)
        : ReadEnd_(DupReadEnd(), poller)
        , Wait_(Wait(ReadEnd_))
    {}

    // A step of the loop ends the wait on a SIGINT.
    bool Waited() const {
        return Wait_.done();
    }

    // Reads the pipe itself when the wait has not ended: a future done at once takes no step.
    bool Interrupted() {
        if (Wait_.done()) {
            Wait_.await_resume();
            return true;
        }
        char byte = 0;
        const auto size = read(InterruptPipe[0], &byte, 1);
        if (size < 0 && errno != EAGAIN && errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "read of the interrupt pipe");
        }
        return size == 1;
    }

private:
    // The handle closes its descriptor, so it reads through a copy of the pipe's.
    static int DupReadEnd() {
        const int fd = dup(InterruptPipe[0]);
        if (fd < 0) {
            throw std::system_error(errno, std::generic_category(), "dup of the interrupt pipe");
        }
        return fd;
    }

    static NNet::TFuture<void> Wait(NNet::TFileHandle& readEnd) {
        char byte = 0;
        while (co_await readEnd.ReadSome(&byte, 1) < 0) {
        }
    }

    TInterruptScope Scope_;
    NNet::TFileHandle ReadEnd_;
    NNet::TFuture<void> Wait_;
};

// Steps the loop on this thread until `future` is done, or throws TInterrupted on a SIGINT; qdbc's
// sync layer will replace it.
template <class T>
T Await(TLoop& loop, TRemoteInterrupt& interrupt, NNet::TFuture<T> future) {
    while (!future.done() && !interrupt.Waited()) {
        loop.Step();
    }
    // Also when `future` is done: a stream whose next batch is always ready stops too.
    if (interrupt.Interrupted()) {
        throw TInterrupted{};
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
int RunRemote(
    NQdb::NClient::TClient& client,
    TLoop& loop,
    TRemoteInterrupt& interrupt,
    std::istream& in,
    const TCliOptions& config)
{
    using namespace NQdb::NClient;
    TSpinner spinner(config);
    const auto fail = [&spinner](const TError& error) {
        spinner.Stop();
        std::cerr << ToString(error) << "\n";
        return 1;
    };
    std::string sql(std::istreambuf_iterator<char>(in), {});
    if (IsBlank(sql)) {
        return 0;
    }
    auto query = Await(loop, interrupt, client.Query(std::move(sql), {.PlanWidth = config.PlanWidth}));
    if (!query) {
        return fail(query.error());
    }
    auto event = Await(loop, interrupt, query->Next());
    if (!event) {
        return fail(event.error());
    }
    if (!std::holds_alternative<TStart>(*event)) {
        spinner.Stop();
        std::cerr << "the answer of qdbd does not begin with its columns\n";
        return 1;
    }
    // The sink keeps a reference to the schema of `start`.
    const auto start = std::get<TStart>(std::move(*event));
    const auto sink = MakeSink(*start.Schema, config.Format, spinner);
    while (true) {
        event = Await(loop, interrupt, query->Next());
        if (!event) {
            return fail(event.error());
        }
        if (std::holds_alternative<TProgress>(*event)) {
            continue;
        }
        if (const auto* batch = std::get_if<TBatch>(&*event)) {
            const auto& rows = batch->RowSet();
            if (start.Executed) {
                sink->Write(rows);
            } else {
                spinner.Stop();
                // EXPLAIN: the plan text, a row per line of its string column.
                const auto& plan = rows.Columns[0];
                const auto* offsets = static_cast<const int64_t*>(plan.Offsets);
                for (int64_t row = 0; row < rows.RowCount; ++row) {
                    const auto size = static_cast<size_t>(offsets[row + 1] - offsets[row]);
                    std::cout << std::string_view(plan.Data + offsets[row], size) << "\n";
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
        spinner.Stop();
        sink->Flush();
        // A SIGINT as the answer ended dropped the rest of it.
        if (RunInterrupted) {
            throw TInterrupted{};
        }
        if (config.Timing) {
            PrintCompileTimes(start.PlanningSeconds, start.KernelBuildSeconds, "Jit", start.JitSeconds);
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
            TRemoteInterrupt interrupt(loop.Poller());
            try {
                return RunRemote(client, loop, interrupt, in, current);
            } catch (const TInterrupted&) {
                // Closes the socket of the dropped query now, so qdbd cancels the query at once.
                loop.Step();
                std::cerr << "query cancelled\n";
                return 1;
            }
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
        "  --plan-width <n>             With --connect: the workers qdbd plans for\n"
        "                               (default: its setting; a local run uses --scheduler:plan_width)\n"
#endif
        "  --format <spec>              Output format (default: console)\n"
        "    console                    Aligned table (PostgreSQL style)\n"
        "    csv                        CSV without escaping\n"
        "    <escape>csv                CSV with quoting/escaping\n"
        "    <separator=X>csv           CSV with custom separator X\n"
        "    null                       Consume rows without output\n"
        "  --explain-mode <mode>        explain output: text (default), sexpr, both\n"
        "  --verbose                    Print the logical and runtime plans and the effective settings\n"
        "  --timing                     Print per-phase timings (planning, kernel build, JIT or VM, CPU)\n"
        "  --config <path>              Ini file with engine settings\n"
        "  --help|-h                    Show this help message\n"
        "  --version|-v                 Show version information\n"
        "  --plan-export                Plan/runtime bundle export mode for the web UI\n"
        "                               (--stdin-json --stdout-json [--cache <dir>])\n"
        "\n"
        "Without -i, qdb starts an interactive SQL prompt (statements end with ';').\n"
        "  \\d [table]                   Describe a table\n"
        "  \\explain <text|sexpr|both>   Set the explain output format\n"
        "  \\i <file>                    Run the statements of a file\n"
        "\n"
        "Ctrl-C cancels the running statement, and at the prompt clears the typed lines;\n"
        "with -i the run then ends with exit code 1.\n"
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
        } else if (!std::strcmp(argv[i], "--plan-width")) {
            if (i + 1 >= argc) {
                std::cerr << "--plan-width requires a number\n";
                return 1;
            }
            const std::string_view text = argv[++i];
            size_t width = 0;
            const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), width);
            if (ec != std::errc() || end != text.data() + text.size()) {
                std::cerr << "Invalid --plan-width '" << text << "' (a positive integer)\n";
                return 1;
            }
            config.PlanWidth = width;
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

    if (!MakeInterruptPipe()) {
        std::cerr << "Cannot create a pipe: " << std::strerror(errno) << "\n";
        return 1;
    }
#ifdef QDB_CLIENT
    if (config.Connect) {
        return RunConnected(queryFile, config, configPath.has_value() || !overrides.empty());
    }
    if (config.PlanWidth) {
        std::cerr << "--plan-width requires --connect (a local run uses --scheduler:plan_width)\n";
        return 1;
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
            const TInterruptStop interrupt;
            return RunQuery(current.Syntax, in, current, workers, base, catalog, interrupt.Token());
        });
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
