# MiniRedis Benchmark Plan

Phase 14, Step 14.2. This plan defines the benchmark suite: what is measured,
on which data, and how. The harness (`benchmarks/Benchmark.cpp`) implements
exactly this plan, so the baseline and after-optimization runs are identical.

## Relationship to existing test infrastructure

`tests/stress/StressTest.cpp` (Phase 13) is a **correctness test under load**:
it runs once, checks results and prints single-run timings for information.
It is part of CTest and stays unchanged.

The benchmark suite has a different purpose: repeatable measurement with
warm-up, repetitions, percentiles and allocation counts. It is a separate
executable, **not registered with CTest**, and contains **no timing
assertions**. It reuses the production `miniredis_core` library, and none of
the stress-test code is duplicated.

## Fixed methodology

| Parameter | Value |
|---|---|
| Build | `Release` (GCC: `-O3 -DNDEBUG`) plus the project's warning flags |
| Warm-up | 1 unmeasured repetition before every benchmark |
| Repetitions | 7 measured repetitions (3 at 1,000,000 entries) |
| Batch size | 256 operations per timed batch (the whole pass if smaller) |
| Latency statistics | P50, P95, P99 and maximum of per-batch ns/op, pooled over repetitions |
| Throughput | Operation count ÷ pass time; median, minimum and maximum over repetitions |
| Allocations | Global `operator new` calls and bytes per operation (benchmark-only counter) |
| Access order | Random by default: a fixed Fisher–Yates shuffle driven by `std::mt19937` (seed 20240601) |
| Workload seed | `std::mt19937` with seed 42 |
| Setup | Datasets, keys, values, command lines and operation sequences are all built **before** timing starts. Stores are rebuilt between repetitions, outside the timer. |
| Dead-code protection | Every result passes through a compiler barrier (`doNotOptimize`) and feeds a checksum that is verified after the run |
| Correctness | Each benchmark verifies its own outcome (for example, a GET-hit pass must find every key). A failed check is reported as `FAILED`, never silently ignored. |

`std::mt19937` produces the same sequence on every standard library. The
shuffle is implemented in the harness rather than using `std::shuffle`,
because `std::shuffle`'s algorithm is not specified by the standard and
differs between libraries.

## Key and value profiles

| Profile | Key length | Value length | Note |
|---|---:|---:|---|
| `short` | 8 | 8 | Both fit libstdc++'s 15-byte small-string buffer, so no string heap allocation |
| `medium` | 32 | 128 | Key and value allocate on the heap |
| `long_key` | 256 | 16 | Key hashing and comparison dominate |
| `large_value` | 16 | 4,096 | Value copying dominates |

Keys are unique and deterministic: a prefix character followed by the
zero-padded index. Missing keys use a different prefix character, so they are
guaranteed absent and have the same length as present keys.

## A. Basic storage operations (StorageEngine)

Profile `short`, random access order, at 100, 1,000, 10,000, 100,000 and
1,000,000 entries. 1,000,000 entries is practical: about 150 MB peak on a
13.7 GB machine.

| Benchmark | State before timing | Timed work |
|---|---|---|
| `set_new` | Empty store | Insert N new keys |
| `set_overwrite` | N keys present | Overwrite all N keys |
| `get_hit` | N keys present | GET all N keys |
| `get_miss` | N keys present | GET N absent keys |
| `delete_hit` | N keys present | Delete all N keys |
| `delete_miss` | N keys present | Delete N absent keys |
| `exists_hit` | N keys present | EXISTS for all N keys |
| `exists_miss` | N keys present | EXISTS for N absent keys |

## B. SIZE and CLEAR

| Benchmark | Method |
|---|---|
| `size` | Stores of 0, 100, 10,000 and 1,000,000 entries; 1,000,000 `size()` calls per repetition |
| `clear` | Stores of 100, 1,000, 10,000, 100,000 and 1,000,000 entries; the store is **refilled outside the timer** before every timed `clear()`, so an empty store is never measured. 31 repetitions up to 10,000 entries, 7 at 100,000 and 3 at 1,000,000. |

## C. Key and value sizes

Benchmarks `set_new`, `set_overwrite`, `get_hit`, `get_miss`, `delete_hit` and
`exists_hit`:

- `medium` and `long_key` at 1,000, 10,000 and 100,000 entries
- `large_value` at 1,000 and 10,000 entries (100,000 × 4 KiB would need about 400 MB per copy)

## D. Workload patterns

Run on a store preloaded with 100,000 `short` entries. Each runs 200,000
pre-generated operations, with keys drawn from 200,000 candidates so about
half of all lookups miss.

| Pattern | Mix |
|---|---|
| `read_heavy` | 90% GET, 10% SET |
| `write_heavy` | 10% GET, 90% SET |
| `mixed` | 50% GET, 30% SET, 20% DELETE |
| `delete_heavy` | 20% GET, 20% SET, 60% DELETE |
| `overwrite_hot` | 200,000 overwrites spread over 1,000 hot keys |
| `get_sequential` / `get_random` | 100,000 GET hits in insertion order versus shuffled order |

Insert-only is covered by `set_new` in section A.

## E. Layer benchmarks (no terminal I/O)

100,000 commands, each layer measured separately:

| Benchmark | Measures |
|---|---|
| `parser_set_short` / `parser_get_short` / `parser_set_large` | `Parser::parse` on pre-built lines (`large` uses a 4 KiB value) |
| `processor_set_short` / `processor_get_short` / `processor_get_large` | `CommandProcessor::execute` on pre-parsed `Command` objects |
| `stack_set_get_short` | Parse plus execute, with no streams |
| `cli_in_memory` | `CLI::run` over `std::istringstream` into `std::ostringstream`: parsing, execution, formatting and the per-prompt flush (cheap in memory) |

## F. Memory and hash-table behaviour

- **Process memory** (Windows `PrivateUsage`) at each stage: before, after
  inserting N entries, after deleting half, after deleting the rest, after
  refilling, and after `clear()`. Profiles `short` and `medium`; N = 100,000
  and 1,000,000.
- **Requested heap bytes** per inserted entry, from the allocation counter.
- **Hash-table growth:** a mirror `std::unordered_map<std::string, Entry>` (since
  Step 2; Entry = value + 64-bit version, the same node layout `StorageEngine`
  uses; `std::string` values before Step 2) grown to 1,000,000 entries, recording
  each rehash, the bucket count, the load factor and `max_load_factor`.
- **Rehash cost:** insert 1,000,000 entries into the mirror map with and
  without `reserve(N)`.

## G. Real executable (includes process start and stream I/O)

`MiniRedis.exe` reads a generated script of 100,000 SET, 100,000 GET and EXIT
from a file, with stdout redirected to a file. 5 repetitions, timed as wall
time including process start. It runs only when `--exe <path>` is given,
because it depends on the shell and file system.

These results are **not comparable** to sections A–E, which contain no I/O.
They answer a different question: what an end user piping commands into the
program experiences.

## Noise control

- Each benchmark reports its spread (min and max across repetitions) next to
  the median.
- The full suite is run **twice** for the baseline (an A/A comparison) to
  measure run-to-run noise on this machine. A before/after difference is
  only called an improvement or regression if it is larger than the A/A
  noise for that row.
- The machine is a laptop with frequency scaling and background processes.
  Results are comparable only on the same machine and in the same session
  conditions.

## Running the benchmarks

```
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --target miniredis_bench
build-release/benchmarks/miniredis_bench --exe build-release/MiniRedis.exe
```

Options:
- `--quick`: smaller sizes and fewer repetitions, as a smoke test
- `--reps N`: number of measured repetitions
- `--only <section>`: run one section (`basic`, `size_clear`, `profiles`, `patterns`, `layers`, `memory`, `executable`)
- `--exe PATH`: enable section G

The output is Markdown, so it can be saved straight into
`docs/benchmark_results/`.
