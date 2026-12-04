#pragma once

#include <coroio/http/httpd.hpp>
#include <coroio/actors/actor.hpp>

namespace NQdb {
namespace NHttp {

// Asks the actors through `runtime`, so the requests run on its loop: the loop of a
// TActorSystem, or the home loop of a TPoolActorSystem (Home()).
std::unique_ptr<NNet::IRouter> CreateRouter(NNet::NActors::IActorRuntime* runtime, NNet::NActors::TActorId actorId);

} // namespace NHttp
} // namespace NQdb
