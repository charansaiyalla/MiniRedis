// Entry point of MiniRedisServer: the MiniRedis engine behind a JSON/HTTP API
// for the web GUI and, on two more ports, the TCP line protocol and RESP. All
// front ends share one database. The native CLI (src/main.cpp, executable
// MiniRedis) is a separate program with its own, independent database.
//
// Lifecycle (docs/reliability.md):
//   start-up   configuration -> database -> TCP line server -> RESP server
//              -> HTTP bind; any failure exits with status 1 before serving.
//   running    the main thread serves HTTP; a watcher thread waits for a
//              shutdown signal (server/ShutdownSignal.hpp).
//   shutdown   the watcher stops HTTP (in-flight requests finish), then the
//              main thread stops the RESP and line servers (clients are told,
//              accepted commands finish), then the database and its expiry
//              worker are destroyed. Every thread is joined; none is detached.
//
// Configuration: docs/configuration.md (command line > environment > file >
// default). The watcher thread also reloads logging and the memory limit on
// SIGHUP or when the configuration file is saved.

#include <atomic>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "cluster/ClusterNode.hpp"
#include "config/Config.hpp"
#include "log/Logger.hpp"
#include "metrics/Metrics.hpp"
#include "net/TcpServer.hpp"
#include "net/TcpServerConfig.hpp"
#include "security/Security.hpp"
#include "server/HttpServer.hpp"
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

// Starts a TCP server for `service`, or returns nullptr with an error
// message printed.
template <typename Factory>
std::unique_ptr<miniredis::net::TcpServer> startTcp(const char* label, const miniredis::net::TcpServerConfig& config,
                                                    Factory make)
{
    try {
        auto server = make();
        const std::uint16_t port = server->start();
        // log::print: one piece, never split by a log record from another thread.
        miniredis::log::print(std::string(label) + " on " + config.host + ':' + std::to_string(port) + " (" +
                              std::to_string(server->workerCount()) + " worker threads, at most " +
                              std::to_string(config.maxConnections) + " connections)\n");
        return server;
    } catch (const std::exception& error) {
        miniredis::log::fatal("main", std::string("Could not start the ") + label + " server: " + error.what());
        return nullptr;
    }
}

} // namespace

int main(int argc, char** argv)
{
    ShutdownSignal::install();
    config::ConfigReloader::installSignalHandler();

    const std::vector<std::string> arguments(argv + 1, argv + argc);
    config::Startup startup =
        config::loadForStartup(config::Program::HttpServer, arguments, config::processEnvironment,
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
    miniredis::server::ServerConfig config = settings.http;
    config.maxMemoryBytes = settings.maxMemoryBytes;
    // For GET /api/info.
    for (const auto& view : miniredis::config::settingViews(settings)) {
        config.infoSettings.push_back({view.key, view.value, view.source, view.description, view.reloadable});
    }
    if (settings.tcpEnabled) {
        config.infoListeners.push_back("line protocol " + settings.tcp.host + ":" + std::to_string(settings.tcp.port));
    }
    if (settings.respEnabled) {
        config.infoListeners.push_back("RESP " + settings.resp.host + ":" + std::to_string(settings.resp.port));
    }

    // Declaration order is the reverse of destruction order: the service
    // (the database) outlives every server that refers to it. With
    // persistence enabled, the stored data is recovered here, before any
    // server accepts a client; a failed recovery stops the start-up.
    // Users and roles (docs/security.md) come first: every front end checks
    // requests against them.
    std::optional<miniredis::security::Security> securityStorage;
    std::optional<miniredis::server::MiniRedisService> serviceStorage;
    try {
        securityStorage.emplace(settings.security);
        serviceStorage.emplace(settings.maxMemoryBytes, settings.persistence);
    } catch (const std::exception& error) {
        return fail(error.what());
    }
    miniredis::security::Security& security = *securityStorage;
    miniredis::server::MiniRedisService& service = *serviceStorage;
    service.metrics().setEnabled(settings.metricsEnabled);
    // The cluster node (docs/cluster.md) routes commands and gates writes,
    // so it starts before any client can connect and stops after the
    // client servers (it is declared before them).
    std::unique_ptr<miniredis::cluster::ClusterNode> cluster;
    if (settings.cluster.enabled) {
        try {
            cluster = std::make_unique<miniredis::cluster::ClusterNode>(settings.cluster, service,
                                                                        settings.persistence.enabled);
            cluster->start();
        } catch (const std::exception& error) {
            return fail(std::string("Could not start the cluster node: ") + error.what());
        }
    }
    miniredis::server::HttpServer server(service, config, &security);
    std::vector<miniredis::metrics::Registration> clusterMetrics;
    if (cluster) {
        server.setCluster(cluster.get());
        server.health().add(cluster->healthProbe());
        clusterMetrics = cluster->registerMetrics(service.metrics());
    }
    std::unique_ptr<miniredis::net::TcpServer> tcpServer;
    std::unique_ptr<miniredis::net::TcpServer> respServer;
    // Declared after the servers they read, so destroyed before them.
    std::vector<miniredis::metrics::Registration> serverMetrics;
    if (settings.tcpEnabled) {
        tcpServer = startTcp("TCP line protocol", settings.tcp, [&] {
            return std::make_unique<miniredis::net::TcpServer>(miniredis::net::serviceLineHandler(service, &security),
                                                               settings.tcp);
        });
        if (!tcpServer) {
            return 1;
        }
        server.health().add(miniredis::net::tcpServerProbe(*tcpServer, "tcp"));
        for (auto& registration : miniredis::net::registerServerMetrics(service.metrics(), *tcpServer, "line")) {
            serverMetrics.push_back(std::move(registration));
        }
    } else {
        miniredis::log::print("TCP server disabled (MINIREDIS_TCP_ENABLED)\n");
    }
    if (settings.respEnabled) {
        respServer = startTcp("RESP protocol", settings.resp, [&] {
            return std::make_unique<miniredis::net::TcpServer>(
                miniredis::net::makeRespProtocol(settings.resp.maxRequestBytes),
                miniredis::net::respServiceHandler(service, &security), settings.resp);
        });
        if (!respServer) {
            return 1;
        }
        server.health().add(miniredis::net::tcpServerProbe(*respServer, "resp"));
        for (auto& registration : miniredis::net::registerServerMetrics(service.metrics(), *respServer, "resp")) {
            serverMetrics.push_back(std::move(registration));
        }
    } else {
        miniredis::log::print("RESP server disabled (MINIREDIS_RESP_ENABLED)\n");
    }

    const int port = server.bind();
    if (port < 0) {
        return fail("could not listen on " + config.host + ':' + std::to_string(config.port));
    }
    if (cluster) {
        cluster->setClientAddress(settings.resp.host, respServer ? respServer->port() : 0,
                                  tcpServer ? tcpServer->port() : 0, static_cast<std::uint16_t>(port));
        miniredis::log::print("Cluster '" + settings.cluster.name + "': node " + cluster->id() + ", bus " +
                              settings.cluster.bindHost + ':' + std::to_string(cluster->busPort()) + '\n');
    }

    std::ostringstream banner;
    banner << "MiniRedisServer listening on http://" << config.host << ':' << port << '\n'
           << "Allowed browser origins:";
    for (const std::string& origin : config.allowedOrigins) {
        banner << ' ' << origin;
    }
    banner << "\nMemory limit: "
           << (config.maxMemoryBytes ? std::to_string(*config.maxMemoryBytes) + " bytes (estimated usage, LRU eviction)"
                                     : std::string("none"))
           << '\n'
           << miniredis::persistence::describePersistence(settings.persistence) << '\n'
           << (security.enabled() ? "Authentication: on (users in " + settings.security.usersFile.string() + ")"
                                  : std::string("Authentication: off (every client has full access; "
                                                "MINIREDIS_AUTH=on requires a login)"))
           << "\nPress Ctrl+C to stop.\n";
    miniredis::log::print(banner.str());
    miniredis::log::info("main", "MiniRedisServer started");

    // The watcher turns a signal into HttpServer::stop(), which makes
    // listen() below return. It also ends when listen() returns on its own,
    // or when a TCP server's I/O loop fails (then it stops HTTP too).
    std::atomic<bool> listenEnded{false};
    std::atomic<bool> tcpFailed{false};
    // Reloadable settings: logging and the memory limit. Used by the
    // watcher thread only.
    config::ConfigReloader reloader(config::Program::HttpServer, arguments, config::processEnvironment, settings,
                                    [&service](const config::Config& updated) {
                                        if (const std::string problem = config::applyLogging(updated.log);
                                            !problem.empty()) {
                                            miniredis::log::error("config", problem);
                                        }
                                        service.setMaxMemory(updated.maxMemoryBytes);
                                    });
    std::thread watcher([&] {
        const bool signalled = ShutdownSignal::waitFor([&] {
            (void)reloader.poll();
            if (listenEnded.load()) {
                return true;
            }
            if ((tcpServer && !tcpServer->running()) || (respServer && !respServer->running())) {
                tcpFailed = true;
                return true;
            }
            return false;
        });
        if (signalled) {
            miniredis::log::info("main", "Shutdown requested (" + ShutdownSignal::reason() + ")");
        } else if (tcpFailed) {
            miniredis::log::error("main", "A TCP server stopped unexpectedly; shutting down");
        }
        server.stop();
    });

    const bool ok = server.listen();
    listenEnded = true;
    watcher.join();
    miniredis::log::print("Stopping...\n");
    if (!ok && !ShutdownSignal::requested()) {
        miniredis::log::error("main", "The HTTP server stopped unexpectedly");
    }
    // The TCP servers stop (telling their clients and joining their threads)
    // before the service, and so the database, goes.
    serverMetrics.clear();
    respServer.reset();
    tcpServer.reset();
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
    miniredis::log::info("main", "Shutdown complete");
    ShutdownSignal::markShutdownComplete();
    return (ok && !tcpFailed) ? 0 : 1;
}
