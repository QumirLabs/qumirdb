#pragma once

#include <qdb/io/rowset.h>

#include <memory>
#include <unordered_map>

namespace NQdb {

// The lent batches a task's kernel keeps past its call (qdb_kernel_keep), as
// copies of their descriptors. The destructor releases what the kernel neither
// gave back nor moved into an output: the task was cancelled, cut by a LIMIT, or failed.
class TKeptInputs {
public:
    TKeptInputs() = default;
    ~TKeptInputs();
    TKeptInputs(const TKeptInputs&) = delete;
    TKeptInputs& operator=(const TKeptInputs&) = delete;

    // The input of the next call, the one batch Keep accepts, once: a second
    // copy would own nothing.
    void Lend(TRowSet* input) {
        Lent_ = input;
    }
    // The call's release of input becomes a no-op.
    TRowSet* Keep(TRowSet& input);
    void GiveBack(TRowSet* kept);
    // The take nulled kept's Destroy: the output's owner record releases the
    // batch, so neither this nor the destructor does.
    void Forget(TRowSet* kept);

private:
    TRowSet* Lent_ = nullptr;
    std::unordered_map<TRowSet*, std::unique_ptr<TRowSet>> Kept_;
};

} // namespace NQdb
