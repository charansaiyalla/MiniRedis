// Entry point of MiniRedisTcpServer: one MiniRedis database served over TCP,
// with the line protocol (include/net/LineProtocol.hpp, port 6380) and RESP
// (include/net/RespProtocol.hpp, port 6381) on separate ports. Needs no
// third-party code.
//
// Configuration (docs/configuration.md): command-line options, MINIREDIS_*
// environment variables and an optional configuration file (--config or
// MINIREDIS_CONFIG), validated together before anything starts. Logging and
// the memory limit can be reloaded while running: SIGHUP, or saving the
// configuration file.
//
// Shutdown: Ctrl+C, Ctrl+Break, SIGTERM (docker stop) or closing the console
// window set a flag (server/ShutdownSignal.hpp); the main thread then stops
// the RESP server and the line server (each tells its clients and finishes
// the commands it accepted), then persistence (final snapshot, flush) and
// the database's expiry worker.
//
// MiniRedisServer (the HTTP build) runs the same TCP servers next to its
// HTTP API on one shared database; this executable is the TCP-only variant.

#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "cluster/ClusterNode.hpp"
#include "config/Config.hpp"
#include "log/Logger.hpp"
#include "metrics/Metrics.hpp"
#include "net/TcpServer.hpp"
#include "security/Security.hpp"
#include "server/MiniRedisService.hpp"
#include "server/ShutdownSignal.hpp"

namespace {

using miniredis::server::ShutdownSignal;
namespace config = miniredis::config;

int fail(const std::string& message)
{
    miniredis::log::fatal("main", message);
    return 1;
}

} // namespace

int main(int argc, char** argv)
{
    // Installed first: a signal during start-up still shuts down cleanly.
    ShutdownSignal::install();
    config::ConfigReloader::installSignalHandler();

    const std::vector<std::string> arguments(argv + 1, argv + argc);
    config::Startup startup =
        config::loadForStartup(config::Program::TcpServer, arguments, config::processEnvironment,
                               config::processEnvironmentNames(), std::cout, std::cerr);
    if (!startup.config) {
        return startup.exitCode;
    }
    const config::Config& settings = *startup.config;
    if (const std::string problem = config::applyLogging(settings.log); !problem.empty()) {
        miniredis::log::error("config", problem + "; logging to standard error only");
    }
    for (const std::string& warning : startup.warnings) {
        miniredis::log::warning("config", warning);
    }
    if (settings.configFile) {
        miniredis::log::info("config", "Configuration file " + settings.configFile->string());
    }

    int exitCode = 0;
    try {
        // Users and roles (docs/security.md); opened before the data, so a
        // bad users file stops the start-up before anything else happens.
        miniredis::security::Security security(settings.security);
        // Declaration order is the reverse of shutdown order: the service
        // (the database) outlives both servers. With persistence enabled,
        // the stored data is recovered here, before any client connects.
        miniredis::server::MiniRedisService service(settings.maxMemoryBytes, settings.persistence);
        service.metrics().setEnabled(settings.metricsEnabled);
        // The cluster node (docs/cluster.md) routes commands and gates
        // writes, so it starts before any client can connect, and stops
        // after the client servers.
        std::unique_ptr<miniredis::cluster::ClusterNode> cluster;
        std::vector<miniredis::metrics::Registration> clusterMetrics;
        if (settings.cluster.enabled) {
            cluster = std::make_unique<miniredis::cluster::ClusterNode>(settings.cluster, service,
                                                                        settings.persistence.enabled);
            cluster->start();
            clusterMetrics = cluster->registerMetrics(service.metrics());
        }
        miniredis::net::TcpServer server(miniredis::net::serviceLineHandler(service, &security), settings.tcp);
        const std::uint16_t port = server.start();
        // Collected even without an HTTP server to serve them: kept for a
        // future endpoint and cheap (docs/metrics.md).
        auto lineMetrics = miniredis::net::registerServerMetrics(service.metrics(), server, "line");
        std::unique_ptr<miniredis::net::TcpServer> respServer;
        std::vector<miniredis::metrics::Registration> respMetrics;
        // The banner is printed in one piece (log::print): cluster threads
        // are already logging, and tools read these lines (docs/cluster.md).
        std::ostringstream banner;
        if (settings.respEnabled) {
            respServer = std::make_unique<miniredis::net::TcpServer>(
                miniredis::net::makeRespProtocol(settings.resp.maxRequestBytes),
                miniredis::net::respServiceHandler(service, &security), settings.resp);
            const std::uint16_t respPort = respServer->start();
            respMetrics = miniredis::net::registerServerMetrics(service.metrics(), *respServer, "resp");
            banner << "MiniRedisTcpServer: RESP on " << settings.resp.host << ':' << respPort
                   << " (connect with: MiniRedisClient " << settings.resp.host << ' ' << respPort << ")\n";
        }
        if (cluster) {
            cluster->setClientAddress(settings.resp.host, respServer ? respServer->port() : 0, port, 0);
            banner << "Cluster '" << settings.cluster.name << "': node " << cluster->id() << ", bus "
                   << settings.cluster.bindHost << ':' << cluster->busPort() << '\n';
        }

        const auto& tcp = server.config();
        banner << "MiniRedisTcpServer listening on " << tcp.host << ':' << port << " (" << server.workerCount()
               << " worker threads, at most " << tcp.maxConnections << " connections)\n"
               << "Line protocol: connect with MiniRedisClient --line " << tcp.host << ' ' << port << '\n'
               << "Memory limit: "
               << (settings.maxMemoryBytes ? std::to_string(*settings.maxMemoryBytes) + " bytes"
                                           : std::string("none"))
               << '\n'
               << miniredis::persistence::describePersistence(settings.persistence) << '\n'
               << (security.enabled() ? "Authentication: on (users in " + settings.security.usersFile.string() + ")"
                                      : std::string("Authentication: off (every client has full access; "
                                                    "MINIREDIS_AUTH=on requires a login)"))
               << "\nPress Ctrl+C to stop.\n";
        miniredis::log::print(banner.str());
        miniredis::log::info("main", "MiniRedisTcpServer started");

        // Reloadable settings: logging and the memory limit.
        config::ConfigReloader reloader(config::Program::TcpServer, arguments, config::processEnvironment, settings,
                                        [&service](const config::Config& updated) {
                                            if (const std::string problem = config::applyLogging(updated.log);
                                                !problem.empty()) {
                                                miniredis::log::error("config", problem);
                                            }
                                            service.setMaxMemory(updated.maxMemoryBytes);
                                        });

        const bool signalled = ShutdownSignal::waitFor([&] {
            (void)reloader.poll();
            return !server.running() || (respServer && !respServer->running());
        });
        if (signalled) {
            miniredis::log::info("main", "Shutdown requested (" + ShutdownSignal::reason() + ")");
        } else {
            miniredis::log::error("main", "A TCP server stopped unexpectedly; shutting down");
            exitCode = 1;
        }
        miniredis::log::print("Stopping...\n");
        respMetrics.clear(); // before respServer goes
        if (respServer) {
            respServer->stop();
        }
        server.stop();
        clusterMetrics.clear();
        if (cluster) {
            cluster->stop();
        }
        // No client can send a write any more: final snapshot and flush.
        service.closePersistence();
        if (cluster) {
            // The data on disk now matches the replication position.
            cluster->markCleanShutdown();
        }
        // `service` (and its expiry worker) is destroyed at the end of this
        // block, after both servers have stopped and joined their threads.
    } catch (const std::exception& error) {
        exitCode = fail(error.what());
    }
    miniredis::log::info("main", "Shutdown complete");
    ShutdownSignal::markShutdownComplete();
    return exitCode;
}
