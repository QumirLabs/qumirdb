#include "pipeline.h"

#include <qdb/io/rowset.h>
#include <qdb/io/schema.h>
#include <qdb/io/text/sink.h>
#include <qdb/kernel/finalize.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>
#include <qdb/scheduler/settings/settings.h>

#include <qumir/parser/type.h>

#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace NQdb;

// A cross product of six scans takes seconds even over five-row tables and
// would read as a hang; five take over a second.
constexpr size_t MaxScans = 5;

// Compiling the kernels takes superlinear time in their size: grouping sets over
// hundreds of keys need seconds and gigabytes under ASan.
constexpr size_t MaxKernelNodes = 100'000;

// Counts the AST nodes of the kernels, the input of FinalizeKernels.
size_t CountNodes(const std::vector<TGeneratedKernel>& kernels) {
    size_t count = 0;
    std::vector<const NQumir::NAst::TExprPtr*> pending;
    for (const auto& kernel : kernels) {
        pending.push_back(&kernel.Ast);
    }
    while (!pending.empty()) {
        const auto& node = *pending.back();
        pending.pop_back();
        if (!node) {
            continue;
        }
        ++count;
        for (const auto& child : node->Children()) {
            pending.push_back(&child);
        }
    }
    return count;
}

// Lowering, VM kernel compilation and a single-threaded run into a CSV sink, as
// `qdb --sql --kernel:backend=vm --scheduler:mode=single` runs the query.
void Execute(const NCompiler::TPreparedQuery& prepared, bool explain, size_t scans) {
    if (explain) {
        std::ostringstream output;
        NCompiler::Explain(output, prepared.Plan, NCompiler::EExplainMode::Text);
        return;
    }
    if (scans > MaxScans) {
        return;
    }
    NScheduler::TSettings settings;
    settings.Scheduler.Mode = NScheduler::EExecutionMode::SingleThreadedScheduler;
    settings.Scheduler.WorkerCount = 1;
    settings.ScanSplit.MaxScanTasks = 1;
    settings.Kernel.Backend = EKernelBackend::Vm;
    auto lowered = NScheduler::LowerPlanToGraph(
        prepared.Plan, prepared.Types, settings, nullptr, prepared.Annotation);
    if (CountNodes(lowered.Kernels) > MaxKernelNodes) {
        return;
    }
    FinalizeKernels(lowered.Kernels, lowered.Types, lowered.Annotation, settings.Kernel.Backend);
    const auto outputType = lowered.OutputType;
    auto output = NQumir::NAst::TMaybeType<NQumir::NAst::TStructType>(outputType);
    if (!output) {
        return;
    }
    TSchema schema;
    for (const auto& [name, type] : output.Cast()->Fields) {
        schema.Columns.push_back({.Name = name, .Type = type});
    }
    std::ostringstream text;
    TCsvSink sink(schema, text);
    // The single-threaded scheduler takes no threads from it.
    NScheduler::TWorkerPool workers;
    (void)NScheduler::RunPlanIntoSink(lowered, sink, settings, workers, nullptr);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    NFuzz::RunStatements(std::string_view(reinterpret_cast<const char*>(data), size), Execute);
    return 0;
}
