# Benchmark results: thread pool and TCP server

These are raw results from `miniredis_threadpool_bench` and `miniredis_tcp_bench`, in a strict-warnings Release build. The design they measure is described in [networking.md](../networking.md).

Environment: Intel i5-13500H laptop (16 hardware threads), Windows 11, GCC 16.2 (MSYS2 MinGW-w64), `-O3`. Clients and server ran on the same machine, over 127.0.0.1. Figures vary by about ±10–20% between runs; they show orders of magnitude and trends, not exact values.

```powershell
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release
.\build-release\benchmarks\miniredis_threadpool_bench.exe
.\build-release\benchmarks\miniredis_tcp_bench.exe
```

## Thread pool

The task sizes, measured by running them directly:
- "small CPU task": about 5 µs (≈ 193k per second on one thread);
- "large CPU task": about 100 µs (≈ 9.7k per second).

Every figure is the median of 5 runs. One producer thread submits all tasks, then waits for all of them.

| Measurement | Value | Unit |
|---|---:|---|
| direct call, empty task (no pool) | 256,016,385 | tasks/s |
| direct call, small CPU task (no pool) | 192,812 | tasks/s |
| direct call, large CPU task (no pool) | 9,654 | tasks/s |
| `submit()` call, empty task | 740 | ns per submit |
| 1 / 2 / 4 / 8 / 16 workers, empty tasks | 759k / 339k / 265k / 250k / 233k | tasks/s |
| 1 / 2 / 4 / 8 / 16 workers, small CPU tasks | 112k / 209k / 232k / 148k / 125k | tasks/s |
| 1 / 2 / 4 / 8 / 16 workers, large CPU tasks | 8.1k / 15.4k / 25.9k / 44.4k / 81.8k | tasks/s |
| 4 workers, queue capacity 1 / 16 / 1024, small CPU tasks | 73k / 146k / 156k | tasks/s |
| 2 workers, queue 16: `trySubmit` refusals per accepted task | 2.53 | ratio |
| 2 workers, queue 16: `trySubmit`-and-retry throughput | 174k | tasks/s |

What it shows:
- **Overhead.** A task costs about 0.7 µs to submit, mostly the `std::packaged_task` and `std::function` allocations, the mutex and the condition-variable notification. Empty tasks are therefore *slower* in the pool than on one thread, and slower with more workers, because the workers contend for the one queue lock.
- **Scaling.** The pool pays off once a task does real work. Large (≈ 100 µs) tasks scale almost linearly: 8.1k/s → 81.8k/s from 1 to 16 workers (10×; the laptop mixes performance and efficiency cores). Small (≈ 5 µs) tasks peak at about 4 workers: a single producer cannot submit faster than about 1.4M tasks/s, and the shared queue saturates.
- **Queue pressure.** With a queue of 1 the producer blocks after every task and throughput halves. A queue of 16 is nearly as good as 1024. With `trySubmit` against a small queue, the producer is refused about 2.5 times per accepted task. That is cheap (no blocking), but the caller must decide what to do when refused.

## TCP server

Latencies are per request, measured by the client threads; ops/s counts completed requests. "Closed loop" means each client sends one request and waits for its response before the next. Requests alternate SET and GET on 1,000 keys per client.

### Baseline and connection set-up

| Case | ops/s | avg µs | P50 µs | P95 µs | P99 µs |
|---|---:|---:|---:|---:|---:|
| `MiniRedisService::execute`, no network, 1 thread | 4,488,985 | 0.2 | 0.2 | 0.2 | 0.3 |
| `connect()` (1000 sequential connections, 4 workers) | 4,970 | 111.1 | 92.8 | 217.6 | 243.4 |
| `connect()` + first `SIZE` reply | 4,970 | 183.2 | 145.4 | 332.1 | 395.3 |

### One client (4 workers)

| Case | ops/s | avg µs | P50 µs | P95 µs | P99 µs |
|---|---:|---:|---:|---:|---:|
| request/response (SET/GET), 2 s | 26,652 | 37.4 | 35.8 | 39.4 | 84.4 |
| pipelined GET, depth 10 | 243,210 | 4.1 | 3.9 | 4.3 | 8.2 |
| pipelined GET, depth 100 | 1,151,815 | 0.9 | 0.8 | 0.9 | 1.2 |
| pipelined GET, depth 1000 | 1,468,634 | 0.7 | 0.7 | 0.8 | 0.8 |

For pipelining, latency is the batch's time divided by its depth.

### Concurrent clients (16 workers, the default here; 2 s each)

| Clients | ops/s | avg µs | P50 µs | P95 µs | P99 µs |
|---|---:|---:|---:|---:|---:|
| 1 | 26,832 | 37.1 | 35.6 | 38.8 | 83.7 |
| 2 | 50,257 | 39.6 | 38.2 | 42.4 | 76.7 |
| 4 | 65,736 | 60.7 | 58.0 | 75.2 | 100.9 |
| 8 | 70,403 | 113.4 | 109.0 | 160.7 | 231.2 |
| 16 | 53,468 | 298.9 | 271.3 | 479.0 | 581.0 |
| 32 | 49,353 | 647.8 | 609.3 | 956.4 | 1,091.1 |
| 64 | 51,871 | 1,232.8 | 1,157.9 | 1,718.5 | 1,905.2 |

### Worker threads (16 clients; 2 s each)

| Workers | ops/s | avg µs | P50 µs | P95 µs | P99 µs |
|---|---:|---:|---:|---:|---:|
| 1 | 84,350 | 189.5 | 195.3 | 243.7 | 334.1 |
| 2 | 81,839 | 195.3 | 198.3 | 245.6 | 277.4 |
| 4 | 76,775 | 208.1 | 202.4 | 282.4 | 408.0 |
| 8 | 58,356 | 273.9 | 244.7 | 469.3 | 566.8 |
| 16 | 52,316 | 305.5 | 278.9 | 491.7 | 587.4 |

### Saturation

| Case | ops/s | avg µs | P50 µs | P95 µs | P99 µs |
|---|---:|---:|---:|---:|---:|
| 8 busy clients beside 1000 idle connections (4 workers) | 8,276 | 965.6 | 946.6 | 1,113.8 | 1,516.6 |
| 16 of 16 slots taken: connect + `ERR` reply (200 of 200 refused) | 6,527 | 131.7 | 122.3 | 167.5 | 251.2 |

### What it shows

- **Per-request cost is the network path, not the database.** A command costs about 0.2 µs inside the service and about 37 µs over loopback TCP. The difference is the client's `send`/`recv` and the server's poll, read, hand-off to a worker, hand-back, wake-up and write.
- **Pipelining** removes most of that cost: about 43× more `GET`s per second at depth 100 than one at a time.
- **Throughput levels off at about 50–85k requests/s**, reached with 4–8 clients. The single I/O thread does every read, write and poll, and each request crosses threads twice; that thread is the bottleneck. Past the peak, extra clients only add queueing: P99 latency grows roughly in proportion to the number of clients, and nothing is lost or reordered (the tests check this).
- **More workers make these commands slower**, not faster, because each command takes well under a microsecond and the engine has one lock. Extra threads only add context switches on a machine that is also running the clients. The pool is there for isolation and for expensive work, not for these microsecond commands. A deployment can set `MINIREDIS_TCP_WORKERS` low.
- **`poll()` is O(number of connections) per wake-up.** With 1000 idle connections open, every wake-up scans all of them, and throughput for 8 busy clients falls about 8× (70k → 8k requests/s). Idle connections still use no threads and are all served. Removing this cost needs `epoll` (Linux) or I/O completion ports (Windows); that is future work.
- **Refusing a connection is cheap:** about 0.13 ms to connect and receive the "server busy" error.
