#pragma once

#include <coroio/actors/actor.hpp>
#include <qdb/compiler/query.h>
#include <qdb/scheduler/settings/settings.h>
#include "handler_times.h"
#include "query.h"

namespace NQdb {
namespace NRemote {

// Client entry-point: spawns a query actor for each query.
// `settings` lower the queries, which compile on `compile`; non-null `handlerTimes` counts their handlers.
NNet::NActors::IActor* CreateGatewayActor(
    TCompilerFactory compilerFactory,
    NScheduler::TSettings settings,
    TCompileThread& compile,
    std::function<void(const std::string&)> logger,
    THandlerTimes* handlerTimes = nullptr);

} // NRemote
} // NQdb
