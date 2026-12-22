// Soak / stress measurement: a sustained mixed workload against one
// in-process database served over both TCP protocols, with clients that
// connect and disconnect constantly, while process memory is sampled.
// Reports throughput, latency (average, P50, P95, P99), memory at start,
// peak and end, and every error a client saw (connection stability).
// Measurement only: not registered with CTest, no timing assertions.
//
//   cmake --build build-release --target miniredis_soak_bench
//   build-release/benchmarks/miniredis_soak_bench [seconds] [clients]

#include "client/Client.hpp"
#include "net/RespProtocol.hpp"
#include "net/TcpClient.hpp"
#include "net/TcpServer.hpp"
#include "net/WireProtocol.hpp"
#include "server/MiniRedisService.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace miniredis::net;
using miniredis::client::Client;
using miniredis::server::MiniRedisService;
using Clock = std::chrono::steady_clock;

namespace {

double percentile(const std::vector<double>& sorted, double p)
{
    if (sorted.empty()) {
        return 0;
    }
    const auto index = static_cast<std::size_t>(p * static_cast<double>(sorted.size() - 1) + 0.5);
    return sorted[std::min(index, sorted.size() - 1)];
}

double mib(std::size_t bytes)
{
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

} // namespace

int main(int argc, char** argv)
{
    const int seconds = argc > 1 ? std::atoi(argv[1]) : 30;
    const int clients = argc > 2 ? std::atoi(argv[2]) : 16;

    MiniRedisService service;
    TcpServerConfig config;
    config.port = 0;
    config.workerCount = 4;
    config.maxConnections = 256;
    TcpServer line(serviceLineHandler(service), config);
    TcpServer resp(makeRespProtocol(config.maxRequestBytes), respServiceHandler(service), config);
    const std::uint16_t linePort = line.start();
    const std::uint16_t respPort = resp.start();

    const std::size_t memoryStart = miniredis::server::processMemoryBytes().value_or(0);
    std::atomic<std::size_t> memoryPeak{memoryStart};
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> errors{0};
    std::atomic<std::uint64_t> churned{0};
    std::mutex latencyMutex;
    std::vector<double> latencies;

    // Memory sampler.
    std::thread sampler([&] {
        while (!stop.load()) {
            const std::size_t now = miniredis::server::processMemoryBytes().value_or(0);
            std::size_t peak = memoryPeak.load();
            while (now > peak && !memoryPeak.compare_exchange_weak(peak, now)) {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });

    // Workload: half the clients on RESP, half on the line protocol. Mix:
    // 50% GET, 30% SET (values 16 B to 4 KiB, 10% with a TTL), 10% INCR,
    // 5% MGET of 10 keys, 5% DELETE, over 10,000 keys.
    std::vector<std::thread> workers;
    for (int c = 0; c < clients; ++c) {
        workers.emplace_back([&, c] {
            std::mt19937 random(static_cast<unsigned>(c) * 7919u + 1u);
            std::vector<double> own;
            own.reserve(1'000'000);
            const bool useResp = c % 2 == 0;
            try {
                std::unique_ptr<Client> respClient;
                std::unique_ptr<TcpClient> lineClient;
                if (useResp) {
                    respClient = std::make_unique<Client>("127.0.0.1", respPort);
                } else {
                    lineClient = std::make_unique<TcpClient>("127.0.0.1", linePort, 30'000);
                }
                while (!stop.load()) {
                    const std::string key = "key:" + std::to_string(random() % 10'000);
                    const unsigned pick = random() % 100;
                    const auto start = Clock::now();
                    try {
                        if (pick < 50) {
                            useResp ? (void)respClient->get(key) : (void)lineClient->request("GET " + key);
                        } else if (pick < 80) {
                            const std::string value(16 + random() % 4080, 'v');
                            const bool ttl = random() % 10 == 0;
                            if (useResp) {
                                ttl ? respClient->set(key, value, std::chrono::seconds(5)) : respClient->set(key, value);
                            } else {
                                (void)lineClient->request("SET " + key + " " + value + (ttl ? " EX 5" : ""));
                            }
                        } else if (pick < 90) {
                            const std::string counter = "counter:" + std::to_string(random() % 100);
                            useResp ? (void)respClient->increment(counter)
                                    : (void)lineClient->request("INCR " + counter);
                        } else if (pick < 95) {
                            std::vector<std::string> keys;
                            std::string lineRequest = "MGET";
                            for (int k = 0; k < 10; ++k) {
                                keys.push_back("key:" + std::to_string(random() % 10'000));
                                lineRequest += " " + keys.back();
                            }
                            useResp ? (void)respClient->getMany(keys) : (void)lineClient->request(lineRequest);
                        } else {
                            useResp ? (void)respClient->deleteKey(key) : (void)lineClient->request("DELETE " + key);
                        }
                    } catch (const miniredis::client::CommandError&) {
                        // e.g. INCR of a counter that holds text: a valid reply
                    }
                    own.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
                }
            } catch (const std::exception& error) {
                ++errors;
                std::cerr << "client " << c << ": " << error.what() << '\n';
            }
            const std::lock_guard lock(latencyMutex);
            latencies.insert(latencies.end(), own.begin(), own.end());
        });
    }

    // Connection churn: connect, one command, disconnect, as fast as possible.
    std::thread churn([&] {
        while (!stop.load()) {
            try {
                Client client("127.0.0.1", respPort);
                client.ping();
                ++churned;
            } catch (const std::exception&) {
                ++errors;
            }
        }
    });

    const auto start = Clock::now();
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    stop = true;
    for (auto& worker : workers) {
        worker.join();
    }
    churn.join();
    const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    sampler.join();
    const std::size_t memoryEnd = miniredis::server::processMemoryBytes().value_or(0);

    std::sort(latencies.begin(), latencies.end());
    const double average =
        latencies.empty() ? 0 : std::accumulate(latencies.begin(), latencies.end(), 0.0) / static_cast<double>(latencies.size());
    const auto stats = service.stats();
    std::cout << std::fixed << "# MiniRedis soak test\n\n"
              << "| Measure | Value |\n|---|---:|\n"
              << "| Duration | " << std::setprecision(1) << elapsed << " s |\n"
              << "| Clients (half RESP, half line) | " << clients << " |\n"
              << "| Commands | " << latencies.size() << " |\n"
              << "| Throughput | " << std::setprecision(0) << static_cast<double>(latencies.size()) / elapsed
              << " ops/s |\n"
              << "| Latency avg / P50 / P95 / P99 | " << std::setprecision(1) << average << " / "
              << percentile(latencies, 0.50) << " / " << percentile(latencies, 0.95) << " / "
              << percentile(latencies, 0.99) << " us |\n"
              << "| Latency max | " << (latencies.empty() ? 0.0 : latencies.back()) << " us |\n"
              << "| Short connections (connect, PING, close) | " << churned.load() << " |\n"
              << "| Client errors (connection stability) | " << errors.load() << " |\n"
              << "| Process memory start / peak / end | " << mib(memoryStart) << " / " << mib(memoryPeak.load())
              << " / " << mib(memoryEnd) << " MiB |\n"
              << "| Keys at end / estimated engine memory | " << stats.keys << " / " << mib(stats.estimatedMemoryBytes)
              << " MiB |\n"
              << "| Expired / evicted keys | " << stats.expiredKeys << " / " << stats.evictedKeys << " |\n"
              << "| Server connections still open | " << line.activeConnections() + resp.activeConnections()
              << " |\n";
    return errors.load() == 0 ? 0 : 1;
}
