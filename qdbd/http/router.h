#pragma once

#include <coroio/http/httpd.hpp>
#include <coroio/actors/actor.hpp>

namespace NQdb {
namespace NHttp {

// Asks the actors through `runtime`, the Home() of a TPoolActorSystem, so the requests run on
// its home loop.
std::unique_ptr<NNet::IRouter> CreateRouter(NNet::NActors::IActorRuntime* runtime, NNet::NActors::TActorId actorId);

} // namespace NHttp
} // namespace NQdb
