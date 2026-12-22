#include "server/HttpServer.hpp"

#include <algorithm>
#include <exception>
#include <string>
#include <utility>

// Third-party, header-only: cpp-httplib (HTTP) and nlohmann/json (JSON).
// They are included as system headers (see CMakeLists.txt), so the project's
// strict warning flags apply to MiniRedis code only.
#include <httplib.h>
#include <nlohmann/json.hpp>

namespace miniredis::server {

namespace {

using nlohmann::json;
using miniredis::processor::CommandResult;
using miniredis::processor::CommandStatus;

constexpr const char* kJsonType = "application/json";

// Keys and values are always valid UTF-8 when they arrive through this API
// (the JSON parser rejects anything else), but the replace handler makes
// sure a response can never fail to serialise.
std::string toText(const json& body)
{
    return body.dump(-1, ' ', false, json::error_handler_t::replace);
}

void sendJson(httplib::Response& res, int status, const json& body)
{
    res.status = status;
    res.set_content(toText(body), kJsonType);
}

void sendError(httplib::Response& res, int status, const std::string& message)
{
    sendJson(res, status, json{{"status", "error"}, {"error", message}});
}

// The response body for an executed command. Mirrors CommandResult: the
// HTTP request itself succeeded (200); "status" says how the command went.
json commandResultToJson(const CommandResult& result)
{
    switch (result.status) {
    case CommandStatus::SUCCESS:
        return json{{"status", "success"}, {"output", result.message}};
    case CommandStatus::ERROR:
        return json{{"status", "error"}, {"error", result.message}};
    case CommandStatus::EXIT:
        // EXIT ends a session, not the shared server: other clients may be
        // connected. The client decides what to do with it.
        return json{{"status", "exit"}, {"output", result.message}};
    }
    return json{{"status", "error"}, {"error", "Unknown command status."}};
}

// The methods each API path supports (OPTIONS is answered for every path by
// the CORS handler), or nullptr for an unknown path.
const char* allowedMethods(const std::string& path)
{
    if (path == "/api/command") {
        return "POST, OPTIONS";
    }
    if (path == "/api/health" || path == "/api/keys" || path == "/api/stats") {
        return "GET, OPTIONS";
    }
    return nullptr;
}

bool isOriginAllowed(const ServerConfig& config, const std::string& origin)
{
    return std::any_of(config.allowedOrigins.begin(), config.allowedOrigins.end(),
                       [&origin](const std::string& allowed) { return allowed == "*" || allowed == origin; });
}

} // namespace

struct HttpServer::Impl {
    Impl(MiniRedisService& serviceRef, ServerConfig configValue)
        : service(serviceRef), config(std::move(configValue))
    {
        configure();
    }

    void configure();
    void handleCommand(const httplib::Request& req, httplib::Response& res);

    MiniRedisService& service;
    ServerConfig config;
    httplib::Server server;
};

void HttpServer::Impl::configure()
{
    server.set_payload_max_length(config.maxRequestBodyBytes);

    // CORS. Browsers only let a page read responses from another origin if
    // the response names that origin. Requests without an Origin header
    // (curl, tests, server-to-server) are not affected.
    server.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
        const std::string origin = req.get_header_value("Origin");
        const bool allowed = !origin.empty() && isOriginAllowed(config, origin);
        if (allowed) {
            res.set_header("Access-Control-Allow-Origin", origin);
            res.set_header("Vary", "Origin");
        }
        if (req.method == "OPTIONS") {
            // CORS preflight.
            if (!allowed) {
                sendError(res, 403, "Origin not allowed.");
                return httplib::Server::HandlerResponse::Handled;
            }
            res.status = 204;
            res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
            res.set_header("Access-Control-Allow-Headers", "Content-Type");
            res.set_header("Access-Control-Max-Age", "600");
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });

    server.Get("/api/health", [](const httplib::Request&, httplib::Response& res) {
        sendJson(res, 200, json{{"status", "ok"}, {"service", "MiniRedis"}});
    });

    server.Post("/api/command",
                [this](const httplib::Request& req, httplib::Response& res) { handleCommand(req, res); });

    server.Get("/api/keys", [this](const httplib::Request&, httplib::Response& res) {
        const KeyListing listing = service.listKeys(config.keyListLimit);
        json entries = json::array();
        for (const auto& [key, value] : listing.entries) {
            entries.push_back(json{{"key", key}, {"value", value}});
        }
        sendJson(res, 200,
                 json{{"total", listing.total},
                      {"returned", listing.entries.size()},
                      {"limit", config.keyListLimit},
                      {"truncated", listing.truncated},
                      {"entries", std::move(entries)}});
    });

    server.Get("/api/stats", [this](const httplib::Request&, httplib::Response& res) {
        const Stats stats = service.stats();
        json body{{"keys", stats.keys},
                  {"dataBytes", stats.dataBytes},
                  {"estimatedMemoryBytes", stats.estimatedMemoryBytes},
                  {"maxMemoryBytes", nullptr},
                  {"expiringKeys", stats.expiringKeys},
                  {"expiredKeys", stats.expiredKeys},
                  {"evictedKeys", stats.evictedKeys},
                  {"processMemoryBytes", nullptr}};
        if (stats.maxMemoryBytes) {
            body["maxMemoryBytes"] = *stats.maxMemoryBytes;
        }
        if (stats.processMemoryBytes) {
            body["processMemoryBytes"] = *stats.processMemoryBytes;
        }
        sendJson(res, 200, body);
    });

    // Unknown routes, wrong methods and oversized bodies get a JSON body
    // too, unless a handler already wrote one.
    server.set_error_handler([](const httplib::Request& req, httplib::Response& res) {
        // cpp-httplib answers 404 for a known path with the wrong method;
        // report it as 405 with the methods the path does support.
        if (res.status == 404) {
            if (const char* allowed = allowedMethods(req.path)) {
                res.status = 405;
                res.set_header("Allow", allowed);
            }
        }
        if (res.body.empty()) {
            std::string message = "Request failed.";
            switch (res.status) {
            case 404: message = "Not found."; break;
            case 405: message = "Method not allowed."; break;
            case 413: message = "Request body too large."; break;
            default: break;
            }
            sendError(res, res.status, message);
        }
        return httplib::Server::HandlerResponse::Handled;
    });

    server.set_exception_handler([](const httplib::Request&, httplib::Response& res, std::exception_ptr) {
        sendError(res, 500, "Internal server error.");
    });
}

void HttpServer::Impl::handleCommand(const httplib::Request& req, httplib::Response& res)
{
    const json body = json::parse(req.body, nullptr, /*allow_exceptions=*/false);
    if (body.is_discarded()) {
        sendError(res, 400, "Request body must be valid JSON.");
        return;
    }
    if (!body.is_object() || !body.contains("command") || !body["command"].is_string()) {
        sendError(res, 400, "Request body must be a JSON object with a string field \"command\".");
        return;
    }
    const std::string command = body["command"].get<std::string>();
    // One request is one command line, as in the CLI. Line breaks would let
    // a value contain characters the CLI can never produce.
    if (command.find_first_of("\r\n") != std::string::npos) {
        sendError(res, 400, "The command must be a single line.");
        return;
    }
    sendJson(res, 200, commandResultToJson(service.execute(command)));
}

HttpServer::HttpServer(MiniRedisService& service, ServerConfig config)
    : impl_(std::make_unique<Impl>(service, std::move(config)))
{
}

HttpServer::~HttpServer() = default;

int HttpServer::bind()
{
    if (impl_->config.port == 0) {
        return impl_->server.bind_to_any_port(impl_->config.host);
    }
    return impl_->server.bind_to_port(impl_->config.host, impl_->config.port) ? impl_->config.port : -1;
}

bool HttpServer::listen()
{
    return impl_->server.listen_after_bind();
}

void HttpServer::stop()
{
    impl_->server.stop();
}

void HttpServer::waitUntilReady() const
{
    impl_->server.wait_until_ready();
}

} // namespace miniredis::server
