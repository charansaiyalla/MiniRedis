# MiniRedis Performance Metrics

Phase 14, Step 14.1. This document defines what "performance" means for
MiniRedis, how each metric is measured with the tools available, and how much
each measurement can be trusted.

## Measurement environment and its constraints

| Item | Value |
|---|---|
| Platform | Windows 11 (10.0.26300), MSYS2 MinGW-w64 |
| Compiler | GCC 16.2.0, libstdc++ (shared `libstdc++-6.dll`) |
| Timer | `std::chrono::steady_clock` (QueryPerformanceCounter) |
| Timer resolution | 100 ns (measured smallest non-zero delta) |
| Cost of one `steady_clock::now()` | about 24 ns (measured) |

Two consequences shape every metric below:

1. **A single storage operation (tens of nanoseconds) is shorter than the
   timer resolution.** Timing operations one by one would mostly measure the
   clock. Latency is therefore measured over *batches* of operations and
   reported as nanoseconds per operation within each batch. Percentiles are
   percentiles of these batch averages, not of individual operations.
2. **No profiler, sanitizer runtime or heap profiler is available** (no
   `perf`, VTune, Valgrind, Heaptrack, ASan or LSan on this toolchain).
   CPU-level and allocator-level metrics are approximated with benchmark-only
   instrumentation, described below.

## A. Latency

| Metric | What it measures | Why it matters | How it is measured | Directness |
|---|---|---|---|---|
| Average latency | Mean time per operation over a whole pass | The everyday cost of a command | Pass time ÷ operation count, median over repetitions | Direct |
| Median (P50) | Typical batch cost | Robust to outliers (interrupts, page faults) | P50 of per-batch ns/op | Approximated (batch average, not single op) |
| P95 / P99 | Slow-tail batch cost | Shows rehashing spikes, page faults, cache misses | P95/P99 of per-batch ns/op | Approximated (batching smooths single-op spikes) |
| Maximum | Worst batch observed | Reveals one-off stalls such as a large rehash | Max per-batch ns/op | Approximated and noisy (one interrupt can set it) |

A large single rehash inside one batch still shows up in P99 and maximum,
because the whole batch absorbs the stall.

## B. Throughput

| Metric | What it measures | Why it matters | How it is measured | Directness |
|---|---|---|---|---|
| Operations per second | Storage operations completed per second | Headline capacity of the engine | Operation count ÷ pass time | Direct |
| Commands per second | Full commands (parse, execute and, where included, format and stream) per second | What a user or script experiences | Separate benchmarks for each layer and for the real executable | Direct |
| Insert / lookup / delete throughput | Throughput per operation type | Operations have different costs (allocation on insert, copy on GET) | One benchmark per operation | Direct |

## C. Memory

| Metric | What it measures | Why it matters | How it is measured | Directness |
|---|---|---|---|---|
| Process memory | Private committed bytes of the process | Overall footprint | `GetProcessMemoryInfo` → `PrivateUsage` (Windows only; benchmark code only) | Direct for the process, but includes allocator caching |
| Memory per entry | Bytes per stored entry | Capacity planning | (a) Bytes requested from `operator new` per insert, counted exactly; (b) change in private bytes ÷ entries | (a) is exact for requested bytes but excludes allocator headers and alignment; (b) is approximate |
| Growth with size | How memory scales from 100 to 1,000,000 entries | Detects super-linear growth | Private bytes at each size | Approximate |
| Behaviour after DELETE / CLEAR | Whether memory is returned | Long-running sessions | Private bytes after deleting and after `clear()` | Approximate: the C runtime heap may keep freed memory for reuse, so "not returned to the OS" is not necessarily a leak |

The allocation counter replaces the global `operator new` **in the benchmark
executable only**. Production code is untouched.

## D. Scalability

| Metric | What it measures | Why it matters | How it is measured |
|---|---|---|---|
| Small / medium / large datasets | ns/op at 100, 1,000, 10,000, 100,000 and 1,000,000 entries | Hash-table operations should stay close to O(1); growth beyond that points to cache effects or rehashing | Same benchmark at each size |
| Key and value size | ns/op for short (fits in the small-string buffer), medium, long-key and large-value profiles | Strings longer than 15 bytes allocate on the heap in libstdc++, and GET copies the whole value | Same benchmark with each profile |

## E. Efficiency

| Metric | What it measures | Why it matters | How it is measured | Directness |
|---|---|---|---|---|
| CPU time | CPU time spent by the process | Separates computation from waiting | Not measured separately: benchmarks are single-threaded, CPU-bound and contain no I/O, so wall time approximates CPU time. Executable benchmarks include I/O and are reported as wall time only | Approximated |
| Allocations per operation | Heap allocations caused by one operation | Allocation is often the dominant cost of small operations | Global `operator new` counter, benchmark only | Direct (counts calls that reach the replaced `operator new`) |
| Rehashing overhead | Time spent growing the bucket array | Appears as latency spikes during inserts | Insert into a plain `std::unordered_map` with and without `reserve()`, plus the number of rehash events | Approximated with a mirror `std::unordered_map`, because `StorageEngine` does not expose its map |
| Load factor and bucket count | Hash-table density | Explains lookup cost and memory | `bucket_count()`, `load_factor()`, `max_load_factor()` on the mirror map | Direct for the mirror map, which uses the same type and library as `StorageEngine` |

## What is intentionally not measured

- **Multithreaded throughput:** not part of the Phase 14 harness; the engine was single-threaded then. Since Step 5 it is thread-safe, and `miniredis_concurrency_bench` measures throughput with 1–8 threads ([step3_5.md](benchmark_results/step3_5.md)).
- **Network latency:** there is no network layer.
- **Single-operation latency below the timer resolution:** see the
  constraints above.
