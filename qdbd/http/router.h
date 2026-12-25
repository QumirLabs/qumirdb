#pragma once

#include <coroio/http/httpd.hpp>
#include <coroio/actors/actor.hpp>

#include <chrono>
#include <functional>
#include <string>

namespace NQdb {
namespace NHttp {

// Asks the actors through `runtime`, the Home() of a TPoolActorSystem, so the requests run on
// its home loop. A client that leaves a part of its answer unread for `writeTimeout` (0: no limit)
// loses its query and its connection, as on a hang-up, and `logger` notes it.
std::unique_ptr<NNet::IRouter> CreateRouter(NNet::NActors::IActorRuntime* runtime, NNet::NActors::TActorId actorId,
    std::chrono::milliseconds writeTimeout, std::function<void(const std::string&)> logger);

} // namespace NHttp
} // namespace NQdb
