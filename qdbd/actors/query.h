#pragma once

#include <coroio/actors/actor.hpp>
#include <qdbd/actors/compile_thread.h>
#include <qdbd/actors/handler_times.h>
#include <qdb/compiler/query.h>
#include <qdb/scheduler/settings/settings.h>

namespace NQdb {
namespace NRemote {

// Builds a compiler that owns its own table sources; one per query.
using TCompilerFactory = std::function<std::unique_ptr<NCompiler::TQueryCompiler>()>;

// Query orchestrator: lowers a query with `settings`, splits it into one
// fragment per compute actor, starts them and answers with the rows as CSV,
// in parts as they come (see TExecuteQueryResponse).
// The compiler runs on `compile`, which outlives the actor.
// Non-null `handlerTimes` counts the handlers of its collector.
NNet::NActors::IActor* CreateQueryActor(
    TCompilerFactory compilerFactory,
    NScheduler::TSettings settings,
    TCompileThread& compile,
    std::function<void(const std::string&)> logger,
    THandlerTimes* handlerTimes = nullptr);

} // NRemote
} // NQdb
