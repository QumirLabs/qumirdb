#include <qdb/kernel/kept_inputs.h>

#include <qdb/kernel/execution_context.h>
#include <qdb/modules/qumirdb_runtime.h>

#include <stdexcept>
#include <string>

namespace NQdb {

TKeptInputs::~TKeptInputs() {
    for (auto& [ptr, kept] : Kept_) {
        Release(kept.get());
    }
}

TRowSet* TKeptInputs::Keep(TRowSet& input) {
    if (!Lent_ || &input != Lent_) {
        throw std::logic_error("qdb_kernel_keep: the batch is not the call's input, or is kept already");
    }
    Lent_ = nullptr;
    auto kept = std::make_unique<TRowSet>(input);
    input.Destroy = nullptr;
    auto* ptr = kept.get();
    Kept_.emplace(ptr, std::move(kept));
    return ptr;
}

void TKeptInputs::GiveBack(TRowSet* kept) {
    auto node = Kept_.extract(kept);
    if (node.empty()) {
        throw std::logic_error("qdb_kernel_release: the batch is not kept");
    }
    Release(node.mapped().get());
}

void TKeptInputs::Forget(TRowSet* kept) {
    auto it = Kept_.find(kept);
    if (it == Kept_.end()) {
        throw std::logic_error("qdb_kernel_forget: the batch is not kept");
    }
    if (kept->Destroy) {
        throw std::logic_error("qdb_kernel_forget: the batch is not taken into an output");
    }
    Kept_.erase(it);
}

namespace {

TKeptInputs& RunningKeptInputs(const char* call) {
    auto* context = TryExecutionContext();
    if (!context || !context->KeptInputs) {
        throw std::logic_error(std::string(call) + " outside a kernel task");
    }
    return *context->KeptInputs;
}

} // namespace

} // namespace NQdb

extern "C" {

NQdb::TRowSet* qdb_kernel_keep(NQdb::TRowSet* input) {
    return NQdb::RunningKeptInputs("qdb_kernel_keep").Keep(*input);
}

void qdb_kernel_release(NQdb::TRowSet* kept) {
    NQdb::RunningKeptInputs("qdb_kernel_release").GiveBack(kept);
}

void qdb_kernel_forget(NQdb::TRowSet* kept) {
    NQdb::RunningKeptInputs("qdb_kernel_forget").Forget(kept);
}

} // extern "C"
