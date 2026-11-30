#include <coroio/actors/actorsystem.hpp>
#include <qdbd/messages.h>
#include <qdbd/serialization.h>
#include <sstream>
#include "gateway.h"
#include "handler_times.h"
#include "query.h"


namespace NQdb {
namespace NRemote {

using namespace NNet::NActors;

namespace {

struct TGatewayActor : public IBehaviorActor {
    struct TDefaultBehavior : public TBehavior<TDefaultBehavior, TSpawnQueryActor> {
        TDefaultBehavior(
            TCompilerFactory compilerFactory,
            NScheduler::TSettings settings,
            TCompileThread& compile,
            std::function<void(const std::string&)> logger,
            THandlerTimes* handlerTimes)
            : CompilerFactory(std::move(compilerFactory))
            , Settings(std::move(settings))
            , Compile(compile)
            , Logger(logger)
            , HandlerTimes(handlerTimes)
        { }

        void Receive(TSpawnQueryActor&&, TBlob, TActorContext::TPtr ctx) {
            auto* queryActor = TimeHandlers(HandlerTimes, "query",
                CreateQueryActor(CompilerFactory, Settings, Compile, Logger, HandlerTimes));
            auto queryActorId = ctx->Register(std::unique_ptr<IActor>(queryActor));
            Logger("Gateway: got request");
            ctx->Send<TSpawnQueryActorResponse>(ctx->Sender(), TSpawnQueryActorResponse{.ActorId = queryActorId});
        }

        void HandleUnknownMessage(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) {
            std::ostringstream str;
            str << "Gateway: unknown message " << messageId;
            Logger(str.str());
        }

        TCompilerFactory CompilerFactory;
        NScheduler::TSettings Settings;
        TCompileThread& Compile;
        std::function<void(const std::string&)> Logger;
        THandlerTimes* HandlerTimes;
    };

    TGatewayActor(
        TCompilerFactory compilerFactory,
        NScheduler::TSettings settings,
        TCompileThread& compile,
        std::function<void(const std::string&)> logger,
        THandlerTimes* handlerTimes)
        : Behavior(std::move(compilerFactory), std::move(settings), compile, logger, handlerTimes)
    {
        Become(&Behavior);
    }

    TDefaultBehavior Behavior;
};

} // namespace

NNet::NActors::IActor* CreateGatewayActor(
    TCompilerFactory compilerFactory,
    NScheduler::TSettings settings,
    TCompileThread& compile,
    std::function<void(const std::string&)> logger,
    THandlerTimes* handlerTimes)
{
    return new TGatewayActor(std::move(compilerFactory), std::move(settings), compile, logger, handlerTimes);
}

} // namespace NRemote
} // namespace NQdb
