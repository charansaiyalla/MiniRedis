// RESP protocol measurements: codec throughput (encode and decode, no
// network), then request latency and throughput over loopback for RESP and
// the line protocol side by side, with the same server code, the same
// database and the same command mix, so the difference is the protocol.
// Measurement only: not registered with CTest, no timing assertions.
//
//   cmake --build build-release --target miniredis_resp_bench
//   build-release/benchmarks/miniredis_resp_bench

#include "client/Client.hpp"
#include "net/RespProtocol.hpp"
#include "net/TcpClient.hpp"
#include "net/TcpServer.hpp"
#include "net/WireProtocol.hpp"
#include "server/MiniRedisService.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

using namespace miniredis::net;
using miniredis::client::Client;
using miniredis::processor::Reply;
using miniredis::server::MiniRedisService;
using Clock = std::chrono::steady_clock;

namespace {

double secondsSince(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

double percentile(const std::vector<double>& sorted, double p)
{
    if (sorted.empty()) {
        return 0;
    }
    const auto index = static_cast<std::size_t>(p * static_cast<double>(sorted.size() - 1) + 0.5);
    return sorted[std::min(index, sorted.size() - 1)];
}

// --- Codec ------------------------------------------------------------------------

void codecRow(const std::string& name, std::size_t items, std::size_t bytes, double seconds)
{
    std::cout << "| " << name << " | " << std::fixed << std::setprecision(0)
              << static_cast<double>(items) / seconds << " | " << std::setprecision(1)
              << static_cast<double>(bytes) / seconds / (1024.0 * 1024.0) << " |\n";
}

void codecBenchmarks()
{
    std::cout << "\n### Codec (single thread, no network)\n\n| Case | items/s | MiB/s |\n|---|---:|---:|\n";
    constexpr std::size_t kCount = 200'000;
    for (const std::size_t valueSize : {std::size_t{16}, std::size_t{1024}, std::size_t{64 * 1024}}) {
        const std::size_t count = valueSize >= 64 * 1024 ? kCount / 100 : kCount;
        const std::string value(valueSize, 'v');
        // Encode requests.
        std::string encoded;
        auto start = Clock::now();
        for (std::size_t i = 0; i < count; ++i) {
            appendRespCommand(encoded, {"SET", "key:" + std::to_string(i % 1000), value});
        }
        codecRow("encode SET, " + std::to_string(valueSize) + " B value", count, encoded.size(), secondsSince(start));
        // Decode them, in 16 KiB reads as a socket would deliver them.
        RespRequestDecoder decoder(kDefaultMaxRequestBytes);
        std::size_t decoded = 0;
        start = Clock::now();
        for (std::size_t pos = 0; pos < encoded.size(); pos += 16 * 1024) {
            (void)decoder.append(std::string_view(encoded).substr(pos, 16 * 1024));
            while (decoder.next()) {
                ++decoded;
            }
        }
        codecRow("decode SET, " + std::to_string(valueSize) + " B value", decoded, encoded.size(),
                 secondsSince(start));
        // Encode and decode bulk replies.
        std::string replies;
        start = Clock::now();
        for (std::size_t i = 0; i < count; ++i) {
            appendRespReply(replies, Reply::bulk(value));
        }
        codecRow("encode bulk reply, " + std::to_string(valueSize) + " B", count, replies.size(), secondsSince(start));
        RespReplyDecoder replyDecoder;
        decoded = 0;
        start = Clock::now();
        for (std::size_t pos = 0; pos < replies.size(); pos += 16 * 1024) {
            replyDecoder.append(std::string_view(replies).substr(pos, 16 * 1024));
            while (replyDecoder.next()) {
                ++decoded;
            }
        }
        codecRow("decode bulk reply, " + std::to_string(valueSize) + " B", decoded, replies.size(),
                 secondsSince(start));
    }
}

// --- Over TCP -------------------------------------------------------------------------

struct Servers {
    Servers()
        : line(serviceLineHandler(service), config()),
          resp(makeRespProtocol(kDefaultMaxRequestBytes), respServiceHandler(service), config()),
          linePort(line.start()), respPort(resp.start())
    {
        for (int i = 0; i < 1000; ++i) {
            (void)service.execute("SET key" + std::to_string(i) + " value" + std::to_string(i));
        }
    }
    static TcpServerConfig config()
    {
        TcpServerConfig c;
        c.port = 0;
        c.workerCount = 4;
        return c;
    }
    MiniRedisService service;
    TcpServer line;
    TcpServer resp;
    std::uint16_t linePort;
    std::uint16_t respPort;
};

// A per-thread function performing request number i.
using Operation = std::function<void(int)>;
using OperationFactory = std::function<Operation(int client)>;

void closedLoop(const std::string& name, int clients, std::chrono::milliseconds duration,
                const OperationFactory& factory)
{
    std::vector<std::vector<double>> perClient(static_cast<std::size_t>(clients));
    std::atomic<bool> go{false};
    std::atomic<int> ready{0};
    std::vector<std::thread> threads;
    for (int c = 0; c < clients; ++c) {
        threads.emplace_back([&, c] {
            Operation operation = factory(c);
            auto& latencies = perClient[static_cast<std::size_t>(c)];
            latencies.reserve(400'000);
            ++ready;
            while (!go.load()) {
                std::this_thread::yield();
            }
            const auto end = Clock::now() + duration;
            for (int i = 0; Clock::now() < end; ++i) {
                const auto start = Clock::now();
                operation(i);
                latencies.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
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
    const double seconds = secondsSince(start);
    std::vector<double> all;
    for (auto& latencies : perClient) {
        all.insert(all.end(), latencies.begin(), latencies.end());
    }
    std::sort(all.begin(), all.end());
    const double average = all.empty() ? 0 : std::accumulate(all.begin(), all.end(), 0.0) / static_cast<double>(all.size());
    std::cout << "| " << name << " | " << clients << " | " << std::fixed << std::setprecision(0)
              << static_cast<double>(all.size()) / seconds << " | " << std::setprecision(1) << average << " | "
              << percentile(all, 0.50) << " | " << percentile(all, 0.95) << " | " << percentile(all, 0.99) << " |\n";
}

std::string keyFor(int client, int i)
{
    return "c" + std::to_string(client) + "_" + std::to_string(i % 1000);
}

void networkBenchmarks()
{
    Servers servers;
    constexpr auto kDuration = std::chrono::milliseconds(2000);
    std::cout << "\n### Request/response over loopback (alternating SET and GET, 4 workers)\n\n"
              << "| Case | clients | ops/s | avg us | P50 us | P95 us | P99 us |\n|---|---:|---:|---:|---:|---:|---:|\n";
    for (const int clients : {1, 4, 16}) {
        closedLoop("line protocol", clients, kDuration, [&](int c) -> Operation {
            auto client = std::make_shared<TcpClient>("127.0.0.1", servers.linePort, 30'000);
            return [client, c](int i) {
                const std::string key = keyFor(c, i);
                (void)client->request(i % 2 == 0 ? "SET " + key + " v" : "GET " + key);
            };
        });
        closedLoop("RESP (client library)", clients, kDuration, [&](int c) -> Operation {
            auto client = std::make_shared<Client>("127.0.0.1", servers.respPort);
            return [client, c](int i) {
                const std::string key = keyFor(c, i);
                if (i % 2 == 0) {
                    client->set(key, "v");
                } else {
                    (void)client->get(key);
                }
            };
        });
    }

    std::cout << "\n### Pipelining (one client; each operation is one batch)\n\n"
              << "| Case | clients | batches/s | avg us | P50 us | P95 us | P99 us |\n|---|---:|---:|---:|---:|---:|---:|\n";
    for (const int depth : {16, 128}) {
        closedLoop("RESP executeBatch, depth " + std::to_string(depth), 1, kDuration, [&](int) -> Operation {
            auto client = std::make_shared<Client>("127.0.0.1", servers.respPort);
            auto batch = std::make_shared<std::vector<std::vector<std::string>>>();
            for (int i = 0; i < depth; ++i) {
                batch->push_back({"GET", "key" + std::to_string(i)});
            }
            return [client, batch](int) { (void)client->executeBatch(*batch); };
        });
    }

    std::cout << "\n### Value size (one client, GET of a stored value)\n\n"
              << "| Case | clients | ops/s | avg us | P50 us | P95 us | P99 us |\n|---|---:|---:|---:|---:|---:|---:|\n";
    for (const std::size_t size : {std::size_t{16}, std::size_t{4096}, std::size_t{256 * 1024}}) {
        const std::string key = "sized" + std::to_string(size);
        (void)servers.service.execute("SET " + key + " " + std::string(size, 'x'));
        closedLoop("line GET " + std::to_string(size) + " B", 1, kDuration / 2, [&](int) -> Operation {
            auto client = std::make_shared<TcpClient>("127.0.0.1", servers.linePort, 30'000);
            return [client, key](int) { (void)client->request("GET " + key); };
        });
        closedLoop("RESP GET " + std::to_string(size) + " B", 1, kDuration / 2, [&](int) -> Operation {
            auto client = std::make_shared<Client>("127.0.0.1", servers.respPort);
            return [client, key](int) { (void)client->get(key); };
        });
    }
}

} // namespace

int main()
{
    std::cout << "# MiniRedis RESP benchmark\n\nHardware threads: " << std::thread::hardware_concurrency()
              << ". Loopback only: these numbers measure software overhead, not a network.\n";
    codecBenchmarks();
    networkBenchmarks();
    return 0;
}
