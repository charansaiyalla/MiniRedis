# Steps 3–5 measurements: TTL, LRU and locking

Measured on 2026-12-22. These figures show what TTL, memory accounting/LRU and
the engine lock cost. They are not a claim that anything became faster: the
features add work to every operation.

## Environment

| Item | Value |
|---|---|
| Compiler | GCC 16.2.0 (MSYS2 MinGW-w64) |
| Flags | `-std=c++20 -O3 -DNDEBUG` |
| Platform | Windows 11, 16 logical processors, 14 GiB RAM |
| Program | `benchmarks/ConcurrencyBenchmark.cpp` (`miniredis_concurrency_bench`) |
| Method | 400,000 operations per run, median of 5 runs; single-thread rows run twice per engine, interleaved |

Laptop measurements with background activity: the two interleaved rounds
differ by up to ~45% for SET of new keys (allocation-heavy), so treat SET
differences below that size as noise. GET and INCR were stable within ~10%.

## Single thread: three engines, same benchmark source

The same file was compiled with `MINIREDIS_BENCH_SINGLE_ONLY` against:

- **HEAD** – the Step 2 engine (`22a89a1`): no TTL, no LRU, no lock;
- **Step 4** – TTL + memory accounting + LRU, no lock;
- **Step 5** – the current engine (Step 4 + one mutex per engine).

| Operation | HEAD (round 1 / 2) | Step 4 (round 1 / 2) | Step 5 (round 1 / 2) |
|---|---:|---:|---:|
| SET, new keys | 2.11M / 1.90M | 1.48M / 1.51M | 1.03M / 1.50M |
| GET, hits | 8.78M / 9.78M | 3.18M / 3.55M | 2.69M / 3.00M |
| INCR, one key | 43.7M / 44.0M | 13.1M / 12.6M | 10.6M / 10.5M |

(operations per second)

What this shows:

- **The lock (Step 4 → Step 5)** costs about 15–20% on GET and INCR. An
  uncontended `std::mutex` lock/unlock pair is cheap, but these operations take
  only ~100–300 ns, so it is visible.
- **TTL and LRU bookkeeping (HEAD → Step 4)** cost far more: GET is ~2.7×
  slower and INCR ~3.4× slower. Every read now checks the expiry, every
  successful read or write moves the key to the front of the LRU list, and
  every write updates the memory totals and reclaims up to 20 expired keys.
- SET of new keys pays for a second allocation per key (the LRU list node).

## Multiple threads (Step 5 engine only)

| Threads | SET, different keys | SET, same key | INCR, same key |
|---:|---:|---:|---:|
| 1 | 1.76M | – | 12.8M |
| 2 | 1.40M | 10.1M | 6.30M |
| 4 | 1.27M | 9.38M | 6.71M |
| 8 | 1.11M | 8.24M | 6.05M |

(operations per second, all threads together; the 1-thread row is from the same run)

- Throughput **does not scale** with threads: one mutex serialises every
  operation, and contention makes the total lower than with one thread
  (about half for INCR on one key, where each operation is shortest).
  This is the expected cost of the chosen design (correctness first, see
  `docs/design_decisions.md`), not a defect.
- Every INCR run checked that the final counter equalled the number of
  increments: no lost updates.

## Memory per entry

`miniredis_bench --only memory`, `short` profile (keys `key:N`, short values):

| Entries | Step 2 (`step2_memory.md`) | Steps 3–5 |
|---:|---:|---:|
| 100,000 | 115.3 B, 1 allocation | 163.3 B, 2 allocations |
| 1,000,000 | 110.8 B, 1 allocation | 158.8 B, 2 allocations |

`medium` profile (32-byte keys, 128-byte values, each with its own heap block):

| Entries | Step 2 | Steps 3–5 |
|---:|---:|---:|
| 100,000 | 277.3 B, 3 allocations | 325.3 B, 4 allocations |
| 1,000,000 | 272.8 B, 3 allocations | 320.8 B, 4 allocations |

(requested bytes per entry on insert)

The +48 B matches the model in `StorageEngine::entryBytes`: +24 B for the LRU
list node (two links + the key pointer), +16 B for `std::optional` of the
expiry-index iterator and +8 B for the LRU iterator in each map node. Keys with
a TTL also add an expiry-index node (48 B in the model: three links and a
colour word, plus the time point and key pointer).

## Reproduce

```sh
cmake --build build-release --target miniredis_concurrency_bench miniredis_bench
build-release/benchmarks/miniredis_concurrency_bench
build-release/benchmarks/miniredis_bench --only memory
```

For an older engine, compile the benchmark directly against that tree:

```sh
g++ -std=c++20 -O3 -DNDEBUG -DMINIREDIS_BENCH_SINGLE_ONLY -I<tree>/include \
    benchmarks/ConcurrencyBenchmark.cpp <tree>/src/storage/StorageEngine.cpp -o bench_old
```
