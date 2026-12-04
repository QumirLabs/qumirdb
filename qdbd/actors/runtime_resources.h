#pragma once

#include <atomic>
#include <memory>

#include <qdb/io/parquet/table_cache.h>
#include <qdb/scheduler/impl/worker_pool.h>
#include <qdb/scheduler/settings/settings.h>
#include <qdbd/scheduler/graph_cleaner.h>
#include <qdbd/actors/compile_thread.h>
#include <qdbd/actors/handler_times.h>

namespace NQdb {
namespace NRemote {

struct TRuntimeResources {
    std::atomic<uint64_t> TotalSlots = 0;
    std::atomic<uint64_t> UsedSlots = 0;
    std::atomic<uint64_t> CpuTime = 0;
    // How compute actors build their scheduler; filled once at node start.
    NScheduler::TSchedulerSettings Scheduler;
    NScheduler::TTransportSettings Transport;
    // Tables opened by the node's earlier queries; null opens every file anew.
    std::shared_ptr<TTableCache> Tables;
    // net:io_threads > 0: the I/O threads serialize the chunks the compute actors send;
    // actors:threads > 0: the loops of their sockets do.
    bool SerializeOnIoThreads = false;
    // actors:threads > 0: the Home() of the pool, whose Send takes any thread; the scheduler
    // workers wake the compute actors through it. Null with one actor thread: a notifier wakes them.
    NNet::NActors::IActorRuntime* Runtime = nullptr;
    // jit:perf: the kernel image links write perf jitdump records.
    bool PerfJit = false;
    // The threads of the compute actors' schedulers, kept between queries. Declared
    // before GraphCleaner, so it is joined after the cleaner's thread (see bin/daemon.cpp).
    NScheduler::TWorkerPool Workers;
    // Destroys the graphs of stopped compute actors; null destroys them on the actor thread.
    std::shared_ptr<NScheduler::TGraphCleaner> GraphCleaner;
    // Links the kernel images and builds the graphs of the compute actors that get one.
    TCompileThread* Compile = nullptr;
    // instrumentation:actor_handlers: counts the handlers of the actors the node creates.
    THandlerTimes* HandlerTimes = nullptr;
};

} // namespace NRemote
} // namespace NQdb
