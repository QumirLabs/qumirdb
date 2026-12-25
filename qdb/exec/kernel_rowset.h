#pragma once

#include <qdb/io/rowset.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/modules/qumirdb_runtime.h>

#include <cstdint>

namespace NQdb {

// The inputs a kernel took into an owner record: their count, then qdb_alloc'd
// copies, which release the inputs.
inline int64_t* KernelOwnedInputs(int64_t* owners) {
    return owners + owners[0] + 1;
}

// Destroy callback for rowsets built inside a generated kernel (aggregate_finalize,
// jt_materialize, the filter view): Private is the owner record the kernel left,
// owners[0] = count, then the qdb_alloc'd buffers, then KernelOwnedInputs.
// Kernels set Destroy to null; the host assigns this.
inline void DestroyKernelOwnedRowSet(TRowSet* rowSet) {
    auto* owners = static_cast<int64_t*>(rowSet->Private);
    if (!owners) {
        return;
    }
    const int64_t count = owners[0];
    for (int64_t i = 0; i < count; ++i) {
        qdb_free(reinterpret_cast<void*>(owners[i + 1]));
    }
    const auto* inputs = KernelOwnedInputs(owners);
    for (int64_t i = 0; i < inputs[0]; ++i) {
        auto* input = reinterpret_cast<TRowSet*>(inputs[i + 1]);
        Release(input);
        qdb_free(input);
    }
    qdb_free(owners);
}

// Output may outlive its producer and the query. Its owners list becomes the
// sole owner, so releasing it on another worker never accesses the task heap.
inline void AdoptKernelOwnedRowSet(TRowSet& rowSet) {
    auto* owners = static_cast<int64_t*>(rowSet.Private);
    if (owners) {
        for (int64_t i = 0; i < owners[0]; ++i) {
            TKernelHeap::Detach(reinterpret_cast<void*>(owners[i + 1]));
        }
        const auto* inputs = KernelOwnedInputs(owners);
        for (int64_t i = 0; i < inputs[0]; ++i) {
            TKernelHeap::Detach(reinterpret_cast<void*>(inputs[i + 1]));
        }
        TKernelHeap::Detach(owners);
    }
    rowSet.Destroy = DestroyKernelOwnedRowSet;
}

} // namespace NQdb
