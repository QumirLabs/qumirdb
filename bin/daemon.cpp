#include <charconv>
#include <cstdio>
#include <limits>
#include <optional>
#include <stdexcept>
#include <filesystem>

#include <coroio/all.hpp>
#include <coroio/actors/actorsystem.hpp>
#include <coroio/actors/pool_actorsystem.hpp>
#include <coroio/loop_pool.hpp>
#include <qdbd/http/router.h>
#include <qdbd/actors/compile_thread.h>
#include <qdbd/actors/gateway.h>
#include <qdbd/actors/handler_times.h>
#include <qdbd/actors/scheduler.h>
#include <qdbd/actors/local_scheduler.h>
#include <qdbd/actors/runtime_resources.h>
#include <qdbd/actors.h>
#include <qdbd/io_threads.h>
#include <qdbd/messages.h>
#include <qdbd/serialization.h>
#include <qdbd/time_source.h>

#include <qdb/utils/config.h>
#include <qdb/compiler/query.h>
#include <qdb/io/parquet/table_cache.h>
#include <qdb/kernel/query_modules.h>
#include <qdb/plan/ops/source.h>
#include <qdb/catalog/external_module.h>
#include <qdb/scheduler/settings/engine_settings.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/error.h>

using namespace NNet;
using namespace NNet::NActors;

using namespace NQdb;
using namespace NQdb::NRemote;

namespace {

std::string ResolveTablePath(const std::string& dataDir, std::string_view table)
{
    if (table.ends_with(".parquet")) {
        return std::string(table);
    }
    if (dataDir.empty()) {
        return std::string(table) + ".parquet";
    }
    return dataDir + "/" + std::string(table) + ".parquet";
}

std::optional<int> ParseNumber(std::string_view flag, const std::string& text, int min, int max)
{
    int value = 0;
    const auto* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (text.empty() || ec != std::errc() || ptr != end || value < min || value > max) {
        std::cerr << "Invalid value '" << text << "' for " << flag
                  << ": expected an integer in [" << min << ", " << max << "]\n";
        return std::nullopt;
    }
    return value;
}

// The backends of this build, by coroio's own macros; poll and select always exist.
constexpr std::string_view AvailablePollers =
    "auto"
#ifdef HAVE_EPOLL
    ", epoll"
#endif
#ifdef HAVE_URING
    ", uring"
#endif
#ifdef HAVE_KQUEUE
    ", kqueue"
#endif
    ", poll, select";

void PrintUsage(std::ostream& out, const char* program)
{
    out << "Usage: " << program << " [options]\n"
        << "  --http-port n         HTTP port (default 8080)\n"
        << "  --node-id n           id of this node (default 1)\n"
        << "  --leader-id n         id of the leader node (default 1)\n"
        << "  --node host:port:id   cluster node, repeat for every node; required, one entry must have this node's id\n"
        << "  --data dir            directory with <table>.parquet files\n"
        << "  --config path         engine config file\n"
        << "  --section:key=value   engine config override\n"
        << "                        --net:poller=name network poller, one of: " << AvailablePollers << " (default auto)\n"
        << "                        --net:io_threads=n I/O threads of the sockets, which also serialize and parse the\n"
        << "                          data chunks: 0 on the actor thread, 1 for writes and reads, 2 for writes on one\n"
        << "                          and reads on the other (default 0)\n"
        << "                        --actors:threads=n loops of a thread pool that runs the actors and their\n"
        << "                          sockets, which also serialize and parse the data chunks; 0 runs the actors\n"
        << "                          on one thread (default 0); excludes --net:io_threads\n"
        << "  --help                print this text\n";
}

struct TDaemonOptions {
    TNodeId MyNodeId;
    TNodeId LeaderId;
    int HttpPort;
    std::vector<std::tuple<std::string,int,int>> AllHosts;
    std::string DataDir;
    TEngineSettings Engine;
};

// actors:threads: the actors, their sockets and the HTTP server run on the loops of one pool.
// A data chunk goes to a node as an object: the loop of the node's socket writes it, and the
// loop of an inbound connection parses it.
template <typename TPoller>
int RunOnPool(const TDaemonOptions& options, const char* pollerName, TMessagesFactory& factory,
    const std::shared_ptr<TRuntimeResources>& resources, const TCompilerFactory& compilerFactory)
{
    using TSocket = typename TPoller::TSocket;
    const auto myNodeId = options.MyNodeId;
    // The loops log at once: one call per line, as operator<< on std::cerr from two threads races in libc++.
    auto logger = [](const std::string& msg) {
        std::fprintf(stderr, "[QumirDB] %s\n", msg.c_str());
    };
    factory.RegisterPayloadWriter<TDataChunk>();
    factory.RegisterDeserializer<TDataChunk>();
    resources->SerializeOnIoThreads = true;

    TLoopPool<TPoller> pool(options.Engine.ActorThreads);
    // One per loop with a node, on its poller.
    std::vector<std::unique_ptr<TResolver>> resolvers(pool.Size());
    TPoolActorSystem<TPoller> sys(pool, myNodeId, logger);
    resources->Runtime = &sys.Home();

    // This node listens on the port of its own --node entry.
    std::optional<int> port;
    size_t peers = 0;
    for (const auto& [host, nodePort, nodeId] : options.AllHosts) {
        if (nodeId == myNodeId) {
            port = nodePort;
            continue;
        }
        std::cerr << "Adding node with id: " << nodeId << "\n";
        // Loop 0 reads the first inbound connection, so the first node writes on loop 1.
        const size_t home = ++peers % pool.Size();
        auto& poller = pool.Poller(home);
        if (!resolvers[home]) {
            resolvers[home] = std::make_unique<TResolver>(poller);
        }
        try {
            sys.AddNode(nodeId, std::make_unique<TPoolNode<TPoller>>(pool, home, factory, *resolvers[home],
                [&poller](const TAddress& addr) {
                    return TSocket(poller, addr.Domain());
                },
                THostPort(host, nodePort)));
        } catch (const std::invalid_argument& e) {
            // The pool takes a node id once.
            std::cerr << "Cannot add node with id " << nodeId << ": " << e.what() << "\n";
            return 1;
        }
    }
    if (!port) {
        std::cerr << "Node with id: " << myNodeId << " is not registered. Pass --node host:port:id for it.\n";
        return 1;
    }

    // The listeners and the HTTP server are on loop 0; like the rest, they are set up before the pool starts.
    const TAddress httpAddress{"::", options.HttpPort};
    const TAddress actorSysAddress{"::", *port};
    std::optional<TSocket> httpListenSocket;
    std::optional<TSocket> actorSysListenSocket;
    try {
        httpListenSocket.emplace(pool.Poller(0), httpAddress.Domain());
        httpListenSocket->Bind(httpAddress);
        httpListenSocket->Listen();
        actorSysListenSocket.emplace(pool.Poller(0), actorSysAddress.Domain());
        actorSysListenSocket->Bind(actorSysAddress);
        actorSysListenSocket->Listen();
    } catch (const std::exception& e) {
        std::cerr << "Cannot listen on http port " << options.HttpPort << " and actor port " << *port << ": "
                  << e.what() << "\n";
        return 1;
    }
    const auto httpListenAddress = httpListenSocket->LocalAddr()->ToString();
    const auto actorSysListenAddress = actorSysListenSocket->LocalAddr()->ToString();
    sys.Serve(std::move(*actorSysListenSocket), factory);

    // Declared after the actor system: it stops before the system and its actors go.
    TCompileThread compile;
    compile.Attach(myNodeId, sys.Home());
    resources->Compile = &compile;

    auto* times = resources->HandlerTimes;
    const auto& settings = options.Engine;
    auto gatewayActorId = sys.RegisterWellKnown(TLocalActorId(EWellKnownActors::Gateway), IActor::TPtr(TimeHandlers(times, "gateway",
        CreateGatewayActor(compilerFactory, settings.Scheduler, compile, logger, times))));
    TTimeSource timeSource;
    sys.RegisterWellKnown(TLocalActorId(EWellKnownActors::Scheduler), IActor::TPtr(TimeHandlers(times, "scheduler",
        CreateSchedulerActor(&timeSource, options.LeaderId, logger))));
    uint64_t pingPeriodMs = 1000;
    sys.RegisterWellKnown(TLocalActorId(EWellKnownActors::LocalScheduler), IActor::TPtr(TimeHandlers(times, "local_scheduler",
        CreateLocalScheduler(options.LeaderId, pingPeriodMs, resources))));

    // The requests run on loop 0, where the Asks of Home() resume.
    auto router = NHttp::CreateRouter(&sys.Home(), gatewayActorId);
    TWebServer<TSocket> server(std::move(*httpListenSocket), *router, logger);
    server.Start();

    TFuture<void> handlerReport;
    if (times) {
        handlerReport = [](THandlerTimes& times, TPoller& poller) -> TFuture<void> {
            while (true) {
                co_await poller.Sleep(std::chrono::seconds(5));
                times.Report(std::cerr);
            }
        }(*times, pool.Poller(0));
    }

    std::cerr << "QumirDB poller: " << pollerName << "\n";
    std::cerr << "QumirDB actor threads: " << pool.Size() << "\n";
    std::cerr << "QumirDB listening on " << httpListenAddress << ", " << actorSysListenAddress << "\n";
    pool.Start();
    // The loops run until the process is killed.
    pool.Join();
    return 0;
}

template <typename TPoller>
int RunDaemon(const TDaemonOptions& options, const char* pollerName)
{
    const auto myNodeId = options.MyNodeId;
    const auto leaderId = options.LeaderId;
    const auto httpPort = options.HttpPort;
    const auto& allHosts = options.AllHosts;

    TExternalModuleCatalog catalog;
    std::shared_ptr<const NKernel::TModuleBase> base;
    try {
        base = std::make_shared<const NKernel::TModuleBase>();
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
    const auto& EngineSettings = options.Engine;
    const auto& dataDir = options.DataDir;
    // Shared by planning and the compute actors' graphs.
    auto tablesCache = std::make_shared<TTableCache>();
    // What the node shares with its compute actors; declared before the actor system, so it outlives them.
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler = EngineSettings.Scheduler.Scheduler;
    resources->Transport = EngineSettings.Scheduler.Transport;
    resources->Tables = tablesCache;
    resources->SerializeOnIoThreads = EngineSettings.IoThreads > 0;
    resources->PerfJit = EngineSettings.Scheduler.Jit.Perf;
    // Frees the graphs of finished queries off the actor thread; at most two wait for it.
    resources->GraphCleaner = std::make_shared<NScheduler::TGraphCleaner>(2);
    // Declared before the actor system: its actors count in it until they are destroyed.
    std::optional<THandlerTimes> handlerTimes;
    if (EngineSettings.ActorHandlerTimes) {
        resources->HandlerTimes = &handlerTimes.emplace();
    }
    // At exit the actor system stops the compute actors, whose workers are back in the pool then;
    // the cleaner frees the retired graphs, and resources->Workers joins its threads last. A failed
    // I/O loop aborts the process (io_threads.cpp) and joins nothing.
    auto compilerFactory = [&]() {
        auto tableFactory = [&dataDir, tablesCache](NQumir::NAst::TTypeFactory& types, std::string_view table)
            -> std::expected<NQdb::TOperatorPtr, NQumir::TError>
        {
            const auto path = ResolveTablePath(dataDir, table);
            try {
                return NQumir::MakeIntrusive<TSourceOperator>(types, tablesCache->Open(path), path);
            } catch (const std::exception& e) {
                return std::unexpected(NQumir::TError(
                    "cannot open table '" + std::string(table) + "': " + e.what()));
            }
        };
        return std::make_unique<NCompiler::TQueryCompiler>(base, catalog, tableFactory, EngineSettings.Optimizer);
    };

    TAddress httpAddress{"::", httpPort};

    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TResolver resolver(loop.Poller());

    TMessagesFactory factory;
    RegisterMessages(factory);
    if (EngineSettings.ActorThreads > 0) {
        return RunOnPool<TPoller>(options, pollerName, factory, resources, compilerFactory);
    }

    // Declared before the actor system: it destroys its nodes first.
    std::unique_ptr<IIoThreads> io;
    if (EngineSettings.IoThreads > 0) {
        io = MakeIoThreads<TPoller>(EngineSettings.IoThreads);
    }
    auto makeNode = [&](const THostPort& hostPort) -> std::unique_ptr<INode> {
        if (io) {
            return io->MakeNode(factory, hostPort);
        }
        return std::make_unique<TNode<TPoller>>(
            loop.Poller(),
            factory,
            resolver,
            [&](const TAddress& addr) {
                return typename TPoller::TSocket(loop.Poller(), addr.Domain());
            },
            hostPort
        );
    };

    // This node listens on the port of its own --node entry.
    int port = 0;
    std::vector<TNodeId> nodeIds;
    TActorSystem sys(&loop.Poller(), myNodeId);
    for (const auto& [host, nodePort, nodeId] : allHosts) {
        if (nodeId != myNodeId) {
            std::cerr << "Adding node with id: " << nodeId << "\n";
            sys.AddNode(nodeId, makeNode(THostPort(host, nodePort)));
        } else {
            port = nodePort;
        }
        nodeIds.push_back(nodeId);
    }
    std::sort(nodeIds.begin(), nodeIds.end());
    auto it = std::find(nodeIds.begin(), nodeIds.end(), myNodeId);
    if (it == nodeIds.end()) {
        std::cerr << "Node with id: " << myNodeId << " is not registered. Pass --node host:port:id for it.\n";
        return 1;
    }

    TAddress actorSysAddress{"::", port};
    std::optional<TSocket> httpListenSocket;
    std::optional<TSocket> actorSysListenSocket;
    try {
        httpListenSocket.emplace(loop.Poller(), httpAddress.Domain());
        httpListenSocket->Bind(httpAddress);
        httpListenSocket->Listen();

        if (io) {
            io->ServeInbound(sys, myNodeId, actorSysAddress, factory);
        } else {
            actorSysListenSocket.emplace(loop.Poller(), actorSysAddress.Domain());
            actorSysListenSocket->Bind(actorSysAddress);
            actorSysListenSocket->Listen();
        }
    } catch (const std::exception& e) {
        std::cerr << "Cannot listen on http port " << httpPort << " and actor port " << port << ": " << e.what() << "\n";
        return 1;
    }

    const auto httpListenAddress = httpListenSocket->LocalAddr()->ToString();
    const auto actorSysListenAddress = io
        ? actorSysAddress.ToString()
        : actorSysListenSocket->LocalAddr()->ToString();

    auto logger = [](const std::string& msg) {
        std::cerr << "[QumirDB] " << msg << "\n";
    };

    // Declared after the actor system: it stops before the system and its actors go.
    TCompileThread compile;
    compile.Attach(myNodeId, sys);
    resources->Compile = &compile;

    auto* times = resources->HandlerTimes;
    auto gatewayActorId = sys.RegisterWellKnown(TLocalActorId(EWellKnownActors::Gateway), IActor::TPtr(TimeHandlers(times, "gateway",
        CreateGatewayActor(compilerFactory, EngineSettings.Scheduler, compile, logger, times))));
    auto router = NHttp::CreateRouter(&sys, gatewayActorId);

    TWebServer<TSocket> server(std::move(*httpListenSocket), *router, logger);
    server.Start();

    if (io) {
        sys.ServeOutbound();
    } else {
        // V2 leaves payloads in its read chunks, so received TDataChunk row sets point into them.
        sys.Serve<TSocket, TZeroCopyEnvelopeReaderV2>(std::move(*actorSysListenSocket));
    }

    TTimeSource timeSource;
    sys.RegisterWellKnown(TLocalActorId(EWellKnownActors::Scheduler), IActor::TPtr(TimeHandlers(times, "scheduler",
        CreateSchedulerActor(&timeSource, leaderId, logger))));

    uint64_t pingPeriodMs = 1000;
    sys.RegisterWellKnown(TLocalActorId(EWellKnownActors::LocalScheduler), IActor::TPtr(TimeHandlers(times, "local_scheduler",
        CreateLocalScheduler(leaderId, pingPeriodMs, resources))));

    TFuture<void> handlerReport;
    if (times) {
        handlerReport = [](THandlerTimes& times, TPoller& poller) -> TFuture<void> {
            while (true) {
                co_await poller.Sleep(std::chrono::seconds(5));
                times.Report(std::cerr);
            }
        }(*times, loop.Poller());
    }

    std::cerr << "QumirDB poller: " << pollerName << "\n";
    std::cerr << "QumirDB I/O threads: " << EngineSettings.IoThreads << "\n";
    std::cerr << "QumirDB listening on " << httpListenAddress << ", " << actorSysListenAddress << "\n";
    if (io) {
        io->Start();
    }
    loop.Loop();
    // The inbound side delivers to the actor system, so it is destroyed before it.
    if (io) {
        io->Stop();
    }

    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    NNet::TInitializer init;
    // Compute actors link kernel images.
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    TNodeId myNodeId = 1;
    TNodeId leaderId = 1;
    int httpPort = 8080;
    std::vector<std::tuple<std::string,int,int>> allHosts;
    std::optional<std::string> configPath;
    std::string dataDir;
    std::vector<std::string> overrides;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help") {
            PrintUsage(std::cout, argv[0]);
            return 0;
        }
        if (NQdb::NUtils::IsConfigOverride(arg)) {
            overrides.emplace_back(argv[i] + 2);
            continue;
        }
        const bool known = arg == "--http-port" || arg == "--node-id"
            || arg == "--leader-id" || arg == "--node" || arg == "--data" || arg == "--config";
        if (!known) {
            std::cerr << "Unknown argument: " << arg << "\n";
            PrintUsage(std::cerr, argv[0]);
            return 1;
        }
        if (i + 1 >= argc) {
            std::cerr << arg << " requires a value\n";
            return 1;
        }
        const std::string value = argv[++i];
        if (arg == "--http-port") {
            const auto parsed = ParseNumber(arg, value, 0, 65535);
            if (!parsed) {
                return 1;
            }
            httpPort = *parsed;
        } else if (arg == "--node-id" || arg == "--leader-id") {
            const auto parsed = ParseNumber(arg, value, 0, std::numeric_limits<int>::max());
            if (!parsed) {
                return 1;
            }
            (arg == "--node-id" ? myNodeId : leaderId) = *parsed;
        } else if (arg == "--node") {
            // host:port:nodeId
            const auto colon2 = value.rfind(':');
            const auto colon1 = colon2 == std::string::npos || colon2 == 0 ? std::string::npos : value.rfind(':', colon2 - 1);
            if (colon1 == std::string::npos) {
                std::cerr << "Invalid node format. Use host:port:nodeId\n";
                return 1;
            }
            const auto nodePort = ParseNumber(arg, value.substr(colon1 + 1, colon2 - colon1 - 1), 1, 65535);
            const auto nodeId = ParseNumber(arg, value.substr(colon2 + 1), 0, std::numeric_limits<int>::max());
            if (!nodePort || !nodeId) {
                return 1;
            }
            allHosts.emplace_back(value.substr(0, colon1), *nodePort, *nodeId);
            std::cerr << "Node: " << value.substr(0, colon1) << ":" << *nodePort << " with id: " << *nodeId << "\n";
        } else if (arg == "--data") {
            dataDir = value;
        } else {
            configPath = value;
        }
    }

    NUtils::TConfig engineConfig(EngineConfigSchema());
    if (auto loaded = LoadEngineConfig(engineConfig, NQdb::NUtils::DefaultConfigPath(), configPath, overrides); !loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }
    TEngineSettings engineSettings;
    ApplyEngineConfig(engineConfig, engineSettings);
    // Two transports, until the pool replaces the I/O threads.
    if (engineSettings.ActorThreads > 0 && engineSettings.IoThreads > 0) {
        std::cerr << "actors:threads and net:io_threads exclude each other: set one of them\n";
        return 1;
    }
    const TDaemonOptions options{myNodeId, leaderId, httpPort, std::move(allHosts), std::move(dataDir), std::move(engineSettings)};

    switch (options.Engine.Poller) {
    case EPollerBackend::Auto:
        return RunDaemon<TDefaultPoller>(options, "auto");
#ifdef HAVE_EPOLL
    case EPollerBackend::Epoll:
        return RunDaemon<TEPoll>(options, "epoll");
#endif
#ifdef HAVE_URING
    case EPollerBackend::Uring:
        return RunDaemon<TUring>(options, "uring");
#endif
#ifdef HAVE_KQUEUE
    case EPollerBackend::Kqueue:
        return RunDaemon<TKqueue>(options, "kqueue");
#endif
    case EPollerBackend::Poll:
        return RunDaemon<TPoll>(options, "poll");
    case EPollerBackend::Select:
        return RunDaemon<TSelect>(options, "select");
    default:
        std::cerr << "Poller backend '" << engineConfig.GetString("net", "poller")
                  << "' is not available on this platform; available: " << AvailablePollers << "\n";
        return 1;
    }
}
