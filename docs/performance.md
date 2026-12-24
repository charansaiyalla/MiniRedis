# Performance

This is a summary of the Phase 14 performance work. The numbers below come from the detailed reports, which contain the full data and methodology. **Steps 3–5 (TTL, LRU, locking) made storage operations slower;** sections 7 and 11 show the Phase 14 figures, and [Steps 3–5](#steps-35-ttl-lru-and-locking) summarises the re-measurement. The thread pool and the TCP server are measured in [Thread pool and TCP](#thread-pool-and-tcp).

| Document | Content |
|---|---|
| [performance_metrics.md](performance_metrics.md) | What is measured and how; timer limitations |
| [benchmark_plan.md](benchmark_plan.md) | The benchmark specification the harness implements |
| [benchmark_results/baseline.md](benchmark_results/baseline.md) | Full baseline results and run-to-run noise |
| [performance_analysis.md](performance_analysis.md) | Interpretation: scalability, memory, hashing |
| [bottleneck_analysis.md](bottleneck_analysis.md) | Candidates, evidence, decisions |
| [benchmark_results/comparison.md](benchmark_results/comparison.md) | Before/after results of the optimisations |
| [benchmark_results/step3_5.md](benchmark_results/step3_5.md) | Cost of TTL, LRU and the engine lock; multithreaded throughput; memory per entry |
| [benchmark_results/thread_pool_and_tcp.md](benchmark_results/thread_pool_and_tcp.md) | Thread pool overhead and scaling; TCP latency percentiles, throughput, saturation |
| [benchmark_results/cluster.md](benchmark_results/cluster.md) | Single node vs cluster vs shards vs replicas; replication lag, initial sync, slot migration |

All figures were measured on one machine: an Intel i5-13500H laptop with Windows 11, GCC 16.2 and a Release build (`-O3`). They show orders of magnitude and relative costs on that machine; other machines will give different absolute numbers.

## 1. Performance goals

- Establish a reproducible baseline before changing any code.
- Understand where time and memory go, separately for storage operations and for the complete program.
- Apply only optimisations that the measurements justify, without changing behaviour or public APIs.
- Report noise and limitations honestly.

## 2. Metrics

- **Latency:** nanoseconds per operation, as median, P50, P95, P99 and maximum.
- **Throughput:** operations per second.
- **Allocations:** heap allocations and bytes per operation.
- **Memory:** process memory at different stages, and bytes per entry.
- **Hash table:** bucket count, load factor and rehash events.

The details are in [performance_metrics.md](performance_metrics.md).

## 3. Methodology

- **Harness.** A separate executable, `miniredis_bench` (`benchmarks/Benchmark.cpp`), uses the same `miniredis_core` library as the application. It is not part of CTest.
- **Batch timing.** The Windows `steady_clock` only resolves 100 ns, and reading it costs about 25 ns. Single operations are therefore never timed. Operations are timed in batches of 256, and percentiles are computed over per-batch averages.
- **Correctness checks.** Setup work (filling stores, generating keys) happens outside the timed region. Every benchmark verifies its result, and results are kept live so the compiler cannot remove the measured work.
- **Allocation counting** replaces the global `operator new` inside the benchmark executable only; production code is unchanged.
- **Determinism.** Key order uses a fixed-seed Fisher–Yates shuffle (`std::mt19937`, seed 20240601), and workloads use seed 42.

## 4. Warm-up and repetitions

Each benchmark runs one warm-up repetition and then 7 measured repetitions (3 at 1,000,000 entries). `CLEAR` runs 31 repetitions up to 10,000 entries, 7 at 100,000 and 3 at 1,000,000, with the store refilled outside the timer each time. The baseline suite was run twice, to measure the noise between two identical runs.

## 5. Dataset sizes and key/value profiles

- **Store sizes:** 100, 1,000, 10,000, 100,000 and 1,000,000 entries.
- **Key/value profiles** (bytes):
  - short: 8/8
  - medium: 32/128
  - long key: 256/16
  - large value: 16/4096

## 6. Workload patterns

All patterns start from 100,000 preloaded entries and run 200,000 operations over 200,000 candidate keys:
- read-heavy (90% GET)
- write-heavy (90% SET)
- mixed (50/30/20)
- delete-heavy (60% DELETE)
- overwriting a hot set of 1,000 keys
- sequential versus random GET order

Separate benchmarks measure the Parser, the CommandProcessor, parse + execute, the CLI over in-memory streams, and the real executable with piped input (200,001 commands).

## 7. Latency and throughput (baseline)

Storage operations, short profile, random order, median ns per operation:

| Operation | 1,000 entries | 1,000,000 entries |
|---|---:|---:|
| `set`, new key | ≈ 90 | ≈ 610 |
| `set`, overwrite | ≈ 28 | ≈ 228 |
| `get`, hit | ≈ 24 | ≈ 190 |
| `get`, miss | ≈ 15 | ≈ 141 |
| `remove`, hit | ≈ 55 | ≈ 436 |
| `exists`, hit | ≈ 21 | ≈ 174 |
| `size` | ≈ 1 | ≈ 1 |

- The cost of a single operation stays O(1). At 1,000,000 entries it is 6–10× slower than at 1,000, because the table no longer fits in the CPU caches.
- `clear()` is O(N): about 14 ns per entry at small sizes, and 113 ms in total for 1,000,000 entries.
- Keys and values longer than 15 bytes cost extra, because each needs its own heap allocation (libstdc++'s small-string optimisation stores up to 15 characters inline). `get` returns a copy of the value, so large values make `get` slower.

The layers, measured in-process with short commands: parse ≈ 0.12 µs, execute ≈ 0.08–0.15 µs, parse + execute ≈ 0.22 µs per command.

## 8. Memory observations

- **About 159 bytes per entry for short keys and values since Steps 3–5** (see below); the rest of this point describes the Step 2 layout. **About 110 bytes per entry** in Step 2. That is an 88-byte hash node (the key, the value and the entry's 8-byte version number) plus about 23 bytes of bucket arrays. Each key or value longer than 15 bytes adds its own heap block. The operating system charges about 15–20% more because of heap overhead. Before Step 2 the node was 80 bytes and the total about 103 bytes; see [Step 2 memory re-measurement](#step-2-memory-re-measurement).
- **Memory follows the peak, not the current size.** Deleted entries' memory stays with the C runtime heap for reuse, and `clear()` keeps the bucket array. After clearing 1,000,000 entries, the process still holds about 80–90 MiB.
- **Rehashing.** The hash table rehashes 17 times on the way to 1,000,000 entries; the load factor stays between about 0.5 and 1.0. Rehashing costs about 35% of the total time needed to build a 1,000,000-entry store, plus occasional pauses of hundreds of milliseconds. This was measured on a mirror map with and without `reserve()`; `StorageEngine` has no `reserve`.

### Step 2 memory re-measurement

Step 2 stores an `Entry` (value plus a 64-bit version) instead of a bare value. Only the memory section of the benchmark was re-run (Release, same machine, one run, raw output in [benchmark_results/step2_memory.md](benchmark_results/step2_memory.md)). The latency and throughput figures above were **not** re-measured.

| Profile | Entries | Requested bytes per entry, Phase 14 | Requested bytes per entry, Step 2 | Change |
|---|---:|---:|---:|---:|
| short (8/8) | 1,000,000 | 102.8 | 110.8 | +8.0 |
| short (8/8) | 100,000 | 107.3 | 115.3 | +8.0 |
| medium (32/128) | 1,000,000 | 264.8 | 272.8 | +8.0 |
| medium (32/128) | 100,000 | 269.3 | 277.3 | +8.0 |

The increase is exactly the 8 bytes of the version field, as expected: the mirror-map insert after `reserve(N)` now requests 88 bytes per entry instead of 80. Allocations per entry are unchanged (1 for short, 3 for medium). Process private bytes vary between runs by more than 8 bytes per entry, so they are not used for this comparison.

### Steps 3–5: TTL, LRU and locking

Full data: [benchmark_results/step3_5.md](benchmark_results/step3_5.md) (`miniredis_concurrency_bench` and the memory section of `miniredis_bench`, Release, same machine).

| Profile | Entries | Requested bytes per entry, Step 2 | Steps 3–5 | Change |
|---|---:|---:|---:|---:|
| short (8/8) | 1,000,000 | 110.8 | 158.8 | +48.0 |
| short (8/8) | 100,000 | 115.3 | 163.3 | +48.0 |
| medium (32/128) | 1,000,000 | 272.8 | 320.8 | +48.0 |
| medium (32/128) | 100,000 | 277.3 | 325.3 | +48.0 |

- **Memory:** +48 bytes and one more allocation per entry, matching the model: a 24-byte LRU list node, 16 bytes for the optional expiry-index position and 8 for the LRU position. A key with a TTL adds a 48-byte index node.
- **Single-threaded speed** (same benchmark source compiled against each engine): GET on hits fell from about 9 M to about 3.2–3.5 M operations/s with TTL and LRU bookkeeping (Step 4), and to about 2.7–3.0 M with the lock (Step 5); INCR on one key from about 44 M to 13 M and then 10.5 M. The lock itself costs about 15–20%; TTL checks and LRU updates cost more.
- **Several threads:** with one lock per engine, 2, 4 or 8 threads together reach about the same or lower throughput than one thread (INCR on one key: about half). No lost updates were seen.
- **Not re-measured:** the latency tables (sections 7 and 11) and the executable throughput; they describe the Phase 14 engine.

### Thread pool and TCP

Full data: [benchmark_results/thread_pool_and_tcp.md](benchmark_results/thread_pool_and_tcp.md). The programs are `miniredis_threadpool_bench` and `miniredis_tcp_bench` (Release, same machine; TCP over 127.0.0.1, with server and clients in one process).

| Measurement | Result |
|---|---|
| `ThreadPool::submit` | about 0.7 µs per task |
| Pool, ≈ 100 µs tasks, 1 → 16 workers | 8.1k → 81.8k tasks/s (10×) |
| Pool, ≈ 5 µs tasks | peaks at 4 workers (about 232k/s); one producer and one queue lock limit it |
| Pool, queue capacity 1 vs 1024 (4 workers) | 73k vs 156k tasks/s |
| Service call without network | 0.2 µs per command |
| TCP, one client, request/response | 37 µs average, P99 84 µs, about 27k/s |
| TCP, one client, 100 pipelined `GET`s | about 1.15M/s |
| TCP, 8 clients (16 workers) | about 70k/s, P99 0.23 ms |
| TCP, 16 clients, 1 vs 16 workers | 84k vs 52k/s |
| TCP, 8 busy clients beside 1000 idle connections | about 8k/s |
| Connect + first reply | 0.15 ms median |

Interpretation:
- A TCP request costs about 180 times the command itself. The time goes into system calls and two thread hand-offs, not into the database.
- Pipelining recovers most of it.
- The single I/O thread is the throughput ceiling.
- More workers only add context switches for sub-microsecond commands.
- `poll()` makes every wake-up proportional to the number of open connections.

The last three are trade-offs of the chosen design ([design_decisions.md](design_decisions.md#tcp-one-io-thread-plus-the-worker-pool)); `epoll`/IOCP and several I/O threads are listed as future work.

## 9. Bottlenecks identified

Ten candidates were evaluated ([bottleneck_analysis.md](bottleneck_analysis.md)). The main findings:
1. **Console I/O dominated the real program:** at the baseline, about 5.2 µs per piped command, against 0.22 µs for parse + execute. It is about 3.0 µs since the optimisation described in section 11.
2. **The Parser copied each `SET` key and value twice** (through an `std::initializer_list`).
3. **The CommandProcessor copied each `GET` value a second time.**
4. **Rehashing during growth.** Not addressed, because it would need a new public API and no caller knows the final size in advance.

Six other candidates were rejected, with evidence: they had no measurable cost, were inherent to `std::unordered_map`, or would have needed public API changes.

## 10. Optimisations applied

| Change | Where | Effect on behaviour |
|---|---|---|
| Build `SET` arguments in place (`reserve(2)` + `emplace_back`) | `src/parser/Parser.cpp` | None |
| Move the value returned by `StorageEngine::get` into the `GET` result | `src/processor/CommandProcessor.cpp` | None |
| `std::ios::sync_with_stdio(false)` and `std::cin.tie(nullptr)` at the start of `main`; the CLI's prompt flush is kept | `src/main.cpp` | None: output is byte-identical, and the prompt is still shown before every read |

## 11. Before and after

**Copy reductions** ([comparison.md](benchmark_results/comparison.md), sections 1–4):

- **Allocations** (deterministic):
  - Parsing `SET` with a 4 KiB value went from 5 to 3 allocations (8,292 → 4,178 bytes).
  - A processor `GET` of a 4 KiB value went from 2 to 1 allocation (8,194 → 4,097 bytes).
  - All other benchmark rows were unchanged.
- **Time:** in the large-value cases, parsing `SET` became about 27–30% faster and processor `GET` about 23–26% faster. This was consistent over 8 interleaved rounds in both run orders.
- **Short keys and values:** no measurable change. The removed copies were inline string copies.

<a id="console-io-optimisation"></a>**Console I/O optimisation** ([comparison.md](benchmark_results/comparison.md#5-console-io-option-b), section 5):

- **What changed.**
  - By default, libstdc++ synchronises `std::cin`/`std::cout` with C stdio, which routes stream operations through the C library without a C++-side buffer.
  - Turning that off, and untying `std::cin` from `std::cout`, lets the streams buffer normally.
  - The CLI still flushes after every prompt, so interactive use behaves exactly as before.
- **Effect.** The real executable processing 200,001 piped commands became **26–31% faster** in all 8 interleaved rounds: from about 4.2 µs to about 3.0 µs per command.
- **Scope of the gain.**
  - This is an improvement in **application I/O throughput**, measured with piped input and output.
  - It does **not** make the storage engine, the parser or the processor faster. Those are not involved in the change, and their in-process timings are unchanged.
  - A person typing interactively will not notice any difference: both before and after, a command takes microseconds.

The remaining I/O cost is mostly the per-prompt flush (one write per command). That flush is kept deliberately, because removing or conditioning it would change interactive behaviour that the CLI tests verify.

## 12. Measurement limitations

- **Single machine, single toolchain.** A laptop with a hybrid CPU (performance and efficiency cores) and turbo boost; the harness cannot pin cores or frequencies.
- **Noise.** Two identical baseline runs differed by a median of 6.5% per row, and up to 40% in individual rows. Relinking a binary moved unchanged code by up to ±50% in single rows. Timing changes are therefore only claimed when they are consistent across interleaved rounds in both run orders. Allocation counts are exact and are the most reliable evidence.
- **Timer resolution.** 100 ns. Sub-nanosecond results (such as `size()`) mean "negligible", not a precise value.
- **Process memory figures** include the benchmark's own data and allocator caching. They are coarse; requested bytes per entry are the precise figure.
- **Not measured:** network latency of the HTTP server; the TCP server over a real network (only loopback, with clients on the same machine competing for the same cores); other compilers or operating systems. Multithreaded throughput of the engine was measured in Steps 3–5 ([step3_5.md](benchmark_results/step3_5.md)), and of the TCP server in [thread_pool_and_tcp.md](benchmark_results/thread_pool_and_tcp.md).

## Cluster

Measured with `miniredis_cluster_bench`: every node a separate process on loopback, clients on the same laptop, persistence off, median of three runs ([benchmark_results/cluster.md](benchmark_results/cluster.md), with environment, method, ranges and the full tables).

| Workload (ops/s, median) | Single node | 1-node cluster | 3 shards, clients spread | Primary + replica, `min_replicas` 0 | `min_replicas` 1 |
|---|---:|---:|---:|---:|---:|
| SET 64 B, 1 client | 21,640 | 20,345 | 10,428 | 8,100 | 6,965 |
| GET, 1 client | 22,419 | 20,189 | 10,602 | 14,619 | 17,956 |
| SET 64 B, 8 clients | 55,757 | 46,196 | 27,108 | 28,381 | 16,145 |
| GET, 8 clients | 53,422 | 42,897 | 27,094 | 39,510 | 41,617 |
| SET pipelined ×100 | 645,528 | 377,474 | 22,321 | 355,596 | 9,938 |

Other results: a replica stayed within a few hundred records of a primary taking about 30k writes/s; a new replica copied 24 MiB in 1.4 s and 312 MiB in 14.5 s (about 18–22 MiB/s); a slot migration moved about 50,000 small keys in 0.3–0.6 s and about 10,000 keys of 16 KiB in 1.8–3.9 s.

Findings, all with measured evidence in the report:
- Cluster mode with local slots costs little per request but more server CPU per command (pipelined: 377k vs 646k ops/s).
- The replication log's CRC-32 was the main extra cost for large values. It was replaced by a table-sliced CRC-32, measured at 4.3–5.9× the throughput (also used by the AOF and snapshots).
- Forwarding costs one extra round trip (p50 41 → about 100 µs), and forwarded pipelines run command by command (23k vs 646k ops/s): the largest gap, and the main candidate for future work.
- Asynchronous replication costs about a quarter of single-client write throughput. Runs made minutes apart suggested far more (8.1k vs 21.6k ops/s), but alternating a 1-node cluster with a primary + replica under the same conditions gives 0.72–0.78 of the 1-node cluster's SET throughput, while GETs are unaffected. Three optimisations were measured; one was kept (fewer wake-ups), none gained more than the run-to-run spread, and a batching window was rejected ([details](benchmark_results/cluster.md#replication-overhead-alternating-runs)). `min_replicas 1` costs one replica round trip per write by design.
- On one laptop, sharding does not add throughput: the nodes share the same cores. Multi-machine scaling was not measured.
- The write lease (coordinated promotion) costs nothing measurable for request/response traffic: a node that is its own voter reaches 0.99–1.00 of a node without voters, alternating under the same conditions; pipelined writes 0.96 (range 0.87–1.05). A regression check after the final changes (cluster benchmark rows and an A/B run of the RESP benchmark against the last committed version) found no slowdown beyond the spread ([details](benchmark_results/cluster.md#write-lease-overhead-alternating-runs)).
