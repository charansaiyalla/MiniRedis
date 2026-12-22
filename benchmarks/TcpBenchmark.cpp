// TCP server measurements over the loopback interface: connection set-up
// time, request latency (average, P50, P95, P99), throughput as clients and
// worker threads are added, pipelining, and behaviour at saturation. The
// server runs in this process on an ephemeral port; clients are threads
// using the blocking TcpClient. Measurement only: not registered with CTest,
// no timing assertions. Loopback numbers measure the server's software
// overhead, not a real network. See docs/benchmark_results/thread_pool_and_tcp.md.
//
//   cmake --build build-release --target miniredis_tcp_bench
//   build-release/benchmarks/miniredis_tcp_bench

#include "net/TcpClient.hpp"
#include "net/TcpServer.hpp"
#include "server/MiniRedisService.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

using namespace miniredis::net;
using miniredis::server::MiniRedisService;
using Clock = std::chrono::steady_clock;

namespace {

struct Summary {
    double opsPerSecond = 0;
    double averageUs = 0;
    double p50Us = 0;
    double p95Us = 0;
    double p99Us = 0;
};

double percentile(std::vector<double>& sorted, double p)
{
    if (sorted.empty()) {
        return 0;
    }
    const auto index = static_cast<std::size_t>(p * static_cast<double>(sorted.size() - 1) + 0.5);
    return sorted[std::min(index, sorted.size() - 1)];
}

Summary summarise(std::vector<double> latenciesUs, double seconds)
{
    std::sort(latenciesUs.begin(), latenciesUs.end());
    Summary s;
    s.opsPerSecond = static_cast<double>(latenciesUs.size()) / seconds;
    s.averageUs = latenciesUs.empty()
                      ? 0
                      : std::accumulate(latenciesUs.begin(), latenciesUs.end(), 0.0) /
                            static_cast<double>(latenciesUs.size());
    s.p50Us = percentile(latenciesUs, 0.50);
    s.p95Us = percentile(latenciesUs, 0.95);
    s.p99Us = percentile(latenciesUs, 0.99);
    return s;
}

double microsSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

void header(const std::string& title)
{
    std::cout << "\n### " << title << "\n\n"
              << "| Case | ops/s | avg us | P50 us | P95 us | P99 us |\n|---|---:|---:|---:|---:|---:|\n";
}

void row(const std::string& name, const Summary& s)
{
    std::cout << "| " << name << " | " << std::fixed << std::setprecision(0) << s.opsPerSecond << " | "
              << std::setprecision(1) << s.averageUs << " | " << s.p50Us << " | " << s.p95Us << " | " << s.p99Us
              << " |\n";
}

// A server with its own database. Keys are preloaded for the GET mix.
struct Bench {
    explicit Bench(std::size_t workers, std::size_t maxConnections = 1024)
        : server(serviceLineHandler(service), makeConfig(workers, maxConnections)), port(server.start())
    {
        for (int i = 0; i < 1000; ++i) {
            (void)service.execute("SET key" + std::to_string(i) + " value" + std::to_string(i));
        }
    }
    static TcpServerConfig makeConfig(std::size_t workers, std::size_t maxConnections)
    {
        TcpServerConfig config;
        config.port = 0;
        config.workerCount = workers;
        config.maxConnections = maxConnections;
        return config;
    }
    MiniRedisService service;
    TcpServer server;
    std::uint16_t port;
};

// `clients` threads each send request/response pairs (alternating SET and
// GET on their own keys) for `duration`; latency of every request.
Summary closedLoop(Bench& bench, int clients, std::chrono::milliseconds duration)
{
    std::vector<std::vector<double>> perClient(static_cast<std::size_t>(clients));
    std::atomic<bool> go{false};
    std::atomic<int> ready{0};
    std::vector<std::thread> threads;
    for (int c = 0; c < clients; ++c) {
        threads.emplace_back([&, c] {
            TcpClient client("127.0.0.1", bench.port, 30'000);
            auto& latencies = perClient[static_cast<std::size_t>(c)];
            latencies.reserve(200'000);
            ++ready;
            while (!go.load()) {
                std::this_thread::yield();
            }
            const auto end = Clock::now() + duration;
            for (int i = 0; Clock::now() < end; ++i) {
                const std::string key = "c" + std::to_string(c) + "_" + std::to_string(i % 1000);
                const std::string line = i % 2 == 0 ? "SET " + key + " v" : "GET " + key;
                const auto start = Clock::now();
                (void)client.request(line);
                latencies.push_back(microsSince(start));
            }
        });
    }
    while (ready.load() < clients) {
        std::this_thread::yield();
    }
    const auto start = Clock::now();
    go = true;
    for (auto& thread : threads) {
        thread.join();
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    std::vector<double> all;
    for (auto& latencies : perClient) {
        all.insert(all.end(), latencies.begin(), latencies.end());
    }
    return summarise(std::move(all), seconds);
}

} // namespace

int main()
{
    using namespace std::chrono_literals;
    const std::size_t hardware = std::max(1U, std::thread::hardware_concurrency());
    std::cout << "TCP benchmark over 127.0.0.1, hardware threads: " << hardware << '\n';

    // Baseline: the same commands without any network (service called directly).
    {
        Bench bench(1);
        std::vector<double> latencies;
        const auto start = Clock::now();
        for (int i = 0; i < 200'000; ++i) {
            const std::string key = "k" + std::to_string(i % 1000);
            const auto t = Clock::now();
            (void)bench.service.execute(i % 2 == 0 ? "SET " + key + " v" : "GET " + key);
            latencies.push_back(microsSince(t));
        }
        header("Baseline: MiniRedisService::execute, no network");
        row("1 thread, SET/GET", summarise(std::move(latencies), std::chrono::duration<double>(Clock::now() - start).count()));
    }

    // Connection set-up: connect plus the first round trip.
    {
        Bench bench(4);
        std::vector<double> connectUs;
        std::vector<double> firstReplyUs;
        const auto start = Clock::now();
        for (int i = 0; i < 1000; ++i) {
            const auto t = Clock::now();
            TcpClient client("127.0.0.1", bench.port, 30'000);
            connectUs.push_back(microsSince(t));
            (void)client.request("SIZE");
            firstReplyUs.push_back(microsSince(t));
        }
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        header("Connection set-up (1000 sequential connections, 4 workers)");
        row("connect()", summarise(std::move(connectUs), seconds));
        row("connect() + first SIZE reply", summarise(std::move(firstReplyUs), seconds));
    }

    // One client: request/response latency, then pipelining.
    {
        Bench bench(4);
        header("One client, 4 workers");
        row("request/response (SET/GET), 2 s", closedLoop(bench, 1, 2000ms));
        TcpClient client("127.0.0.1", bench.port, 30'000);
        for (const int depth : {10, 100, 1000}) {
            std::string batch;
            for (int i = 0; i < depth; ++i) {
                batch += "GET key" + std::to_string(i % 1000) + "\n";
            }
            std::vector<double> perCommand;
            const auto start = Clock::now();
            for (int round = 0; round < std::max(20, 20000 / depth); ++round) {
                const auto t = Clock::now();
                client.sendRaw(batch);
                for (int i = 0; i < depth; ++i) {
                    (void)client.readResponse();
                }
                const double each = microsSince(t) / depth;
                for (int i = 0; i < depth; ++i) {
                    perCommand.push_back(each);
                }
            }
            row("pipelined GET, depth " + std::to_string(depth) + " (latency = batch time / depth)",
                summarise(std::move(perCommand), std::chrono::duration<double>(Clock::now() - start).count()));
        }
    }

    // Concurrent clients, worker count fixed at the default.
    {
        Bench bench(0);
        header("Concurrent clients, " + std::to_string(bench.server.workerCount()) +
               " workers (default), closed loop, 2 s each");
        for (const int clients : {1, 2, 4, 8, 16, 32, 64}) {
            row(std::to_string(clients) + " client(s)", closedLoop(bench, clients, 2000ms));
        }
    }

    // Worker count with a fixed client count.
    {
        header("Worker threads with 16 clients, closed loop, 2 s each");
        for (const std::size_t workers : {1U, 2U, 4U, 8U, 16U}) {
            Bench bench(workers);
            row(std::to_string(workers) + " worker(s)", closedLoop(bench, 16, 2000ms));
        }
    }

    // Saturation: many open connections, a few of them busy.
    {
        Bench bench(4, 2048);
        std::vector<std::unique_ptr<TcpClient>> idle;
        for (int i = 0; i < 1000; ++i) {
            idle.push_back(std::make_unique<TcpClient>("127.0.0.1", bench.port, 30'000));
        }
        header("Saturation: 1000 idle connections open, 4 workers");
        row("8 busy clients beside 1000 idle ones", closedLoop(bench, 8, 2000ms));
        idle.clear();
    }
    {
        Bench bench(4, 16);
        std::vector<std::unique_ptr<TcpClient>> clients;
        for (int i = 0; i < 16; ++i) {
            clients.push_back(std::make_unique<TcpClient>("127.0.0.1", bench.port, 30'000));
        }
        int refused = 0;
        std::vector<double> refuseUs;
        const auto start = Clock::now();
        for (int i = 0; i < 200; ++i) {
            const auto t = Clock::now();
            TcpClient extra("127.0.0.1", bench.port, 30'000);
            if (extra.readResponse().status == ResponseStatus::Error) {
                ++refused;
            }
            refuseUs.push_back(microsSince(t));
        }
        header("Over the connection limit (16 of 16 slots taken)");
        row("connect + ERR reply, " + std::to_string(refused) + "/200 refused",
            summarise(std::move(refuseUs), std::chrono::duration<double>(Clock::now() - start).count()));
    }
    return 0;
}
