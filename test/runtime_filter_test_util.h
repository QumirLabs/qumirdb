#pragma once

#include <gtest/gtest.h>

#include <qdb/exec/runtime_context.h>
#include <qdb/exec/runtime_filter.h>
#include "test_types.h"

#include <qdb/kernel/compiler.h>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace NQdb::NTest {

// The fold bound of a host whose L2 size is unknown: a filter of at most
// 2 MiB never folds.
inline constexpr size_t UnknownL2CacheBytes = TRuntimeFilter::DefaultBloomBytes;

// Runtime filters work only through the runtime-filter kernel. Each test
// compiles its own, the way lowering does for a query. LLVM must be
// initialized first (TLLVMInitializer).
class TRuntimeFilterTest : public testing::Test {
protected:
    void SetUp() override {
        Context_ = std::make_shared<TRuntimeContext>();
        Context_->RuntimeFilterKernels = TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}).CompileRuntimeFilter().Slot;
    }

    std::shared_ptr<TRuntimeContext> Context_;
};

// Takes a batch of `rows` selected rows as a consumer task does; true when the filter
// probes it.
inline bool TakeBatch(const IRuntimeFilterProbe& filter, TRuntimeFilterProbeState& state, size_t rows) {
    if (!rows) {
        return false;
    }
    const auto batch = filter.NextBatch(state);
    filter.CountBatch(state, rows, batch);
    return batch == ERuntimeFilterBatch::Probe;
}

// Probes the way a consumer task does: an unpublished or inactive filter
// passes every row. Returns one flag per hash.
inline std::vector<uint8_t> ProbeRuntimeFilter(
    IRuntimeFilterProbe& filter, std::span<const uint64_t> hashes)
{
    std::vector<uint8_t> output(hashes.size(), 0xff);
    auto state = filter.CreateProbeState();
    if (TakeBatch(filter, *state, hashes.size())) {
        filter.MayContainBatch(hashes, output, *state, hashes.size());
    }
    return output;
}

inline bool RuntimeFilterMayContain(IRuntimeFilterProbe& filter, uint64_t hash) {
    return ProbeRuntimeFilter(filter, {&hash, 1}).front() != 0;
}

} // namespace NQdb::NTest
