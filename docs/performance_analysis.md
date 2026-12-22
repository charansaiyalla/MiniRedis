# Performance analysis (Phase 14, Step 14.7)

> Historical record of the Phase 14 engine (no TTL, LRU or lock). Steps 3–5 added per-operation bookkeeping and a mutex; their cost is measured in [benchmark_results/step3_5.md](benchmark_results/step3_5.md). The thread pool and TCP server came later. Their analysis (overhead per task, the I/O thread as the throughput ceiling, the O(n) cost of `poll()`) is in [benchmark_results/thread_pool_and_tcp.md](benchmark_results/thread_pool_and_tcp.md) and [performance.md](performance.md#thread-pool-and-tcp). Nothing in this document changes: the TCP layer does not touch the engine's code paths.

This document interprets the baseline in [benchmark_results/baseline.md](benchmark_results/baseline.md). The numbers quoted here are medians from baseline run 1, with run 2 in brackets where the two differ noticeably. Read [baseline.md](benchmark_results/baseline.md#reading-these-numbers) first: two identical runs differ by a median of 6.5% per row and by up to 40% in a few rows. Differences below that level are not interpreted.

Platform: GCC 16.2 / libstdc++ on Windows 11, Intel i5-13500H laptop. libstdc++'s `std::unordered_map` is a node-based, separately chained hash table. Each entry is a heap-allocated node, and lookups follow a pointer from the bucket array to the node chain.

## 1. Scalability with the number of entries

Median ns/op, short profile (8-byte keys and values), random access order:

| Operation | 100 | 1,000 | 10,000 | 100,000 | 1,000,000 | 1M ÷ 1k |
|---|---:|---:|---:|---:|---:|---:|
| `set` new key | 60 | 94 | 131 | 401 [276] | 621 | 6.6× |
| `set` overwrite | 21 | 27 | 53 | 118 | 232 | 8.6× |
| `get` hit | 16 | 23 | 37 | 95 [65] | 194 | 8.5× |
| `get` miss | 8 | 17 | 30 | 98 [59] | 143 | 8.2× |
| `remove` hit | 38 | 53 | 80 | 200 [151] | 457 | 8.6× |
| `remove` miss | 10 | 17 | 44 | 64 | 143 | 8.2× |
| `exists` hit | 15 | 20 | 32 | 85 | 171 | 8.7× |
| `exists` miss | 8 | 13 | 31 | 52 | 134 | 10.6× |

- **Operation count is O(1), but the cost per operation is not constant.** The table grows 1,000× and the per-operation cost grows 6–10×. This is memory hierarchy, not algorithmic complexity:
  - At 1,000 entries, the table plus its nodes is about 100 KB and fits in L2 cache.
  - At 1,000,000 entries, it is about 115 MB, far beyond the 18 MB L3 cache, so a random lookup touches the bucket array and then a node that are both likely cache and TLB misses.
- **Access order confirms this.** At 100,000 entries, `get` in insertion order costs 52 [39] ns, against 84 [71] ns in random order. Insertion order is not memory order in a hash table, but consecutively allocated nodes are close to each other in memory, which helps the cache.
- **Misses are cheaper than hits** at every size. A miss on an empty or short bucket ends after the bucket array access and the (cached) hash comparison, without reading or copying the value.
- **`remove` hit is the most expensive lookup** (about 2× `get`), because it also unlinks the node, frees it, and may have to find the predecessor in the singly linked list.
- **`set` of a new key is the most expensive operation**: one node allocation (see section 3) plus, occasionally, a rehash of the whole table (section 4).
- The 100,000-entry column is the noisiest in the baseline (up to 40% between runs). Its exact values should not be compared with other rows; the trend across sizes is consistent in both runs.

## 2. Key and value size

Median ns/op at 10,000 entries (random order); allocations per operation in brackets:

| Profile (key/value bytes) | `set` new | `set` overwrite | `get` hit | `get` miss | `remove` hit | `exists` hit |
|---|---:|---:|---:|---:|---:|---:|
| short (8/8) | 131 [1] | 53 [0] | 37 [0] | 30 [0] | 80 | 32 |
| medium (32/128) | 313 [3] | 117 [0] | 156 [1] | 46 [0] | 187 | 52 |
| long_key (256/16) | 339 [3] | 172 [0] | 249 [1] | 100 [0] | 285 | 151 |
| large_value (16/4096) | 824 [3] | 708 [0] | 526 [1] | 36 [0] | 343 | 42 |

- **Small-string optimisation (SSO) dominates allocation behaviour.** libstdc++ stores strings of up to 15 characters inside the `std::string` object. Short keys and values never allocate. Any longer key or value needs its own heap block. So `set` of a new medium, long_key or large_value entry costs 3 allocations (node, key, value) instead of 1.
- **`get` returns a copy of the value** (`std::optional<std::string>`). This is free for short values, but costs one allocation plus a copy of the value for anything longer than 15 bytes: 129 bytes per `get` for medium, 4,097 for large_value. Copying 4 KiB per `get` makes a large-value `get` hit about 12× more expensive than `exists` (526 against 42 ns). `exists` and misses never copy the value.
- **Long keys cost time on every operation, hits and misses alike.** Each 256-byte key must be hashed in full, and a hit also compares it in full. `exists` hit takes 151 ns with long keys, against 32 ns with short keys. Long keys are the only profile where misses become expensive (100 ns), because hashing happens before the lookup.
- **Large values cost time when they are copied or freed.** That means `set` (copy in), `get` (copy out), `set` overwrite (copy in, free the old value) and `remove` (free). Lookups that don't touch the value (`exists`, misses) are as cheap as for short keys.

## 3. Memory usage per entry

Requested bytes come from the counting `operator new` in the harness and are exact. Private bytes are what the OS charged the process (Windows `PrivateUsage`) and include allocator overhead.

> **Note (Step 2):** the figures in this section were measured in Phase 14, when each entry stored only a `std::string` value. Step 2 added an 8-byte version to every entry, so the node is now 88 bytes and every requested-bytes figure below is 8 bytes higher. The re-measured values are in [performance.md](performance.md#step-2-memory-re-measurement).

| Profile | Requested bytes per inserted entry (incl. amortised bucket arrays) | Allocations per entry | Private bytes per entry (1,000,000 entries) |
|---|---:|---:|---:|
| short (8/8) | 102.8 (1M), 107.3 (100k) | 1 | ≈ 120 B (114.6 MiB) |
| medium (32/128) | 264.8 (1M), 269.3 (100k) | 3 | ≈ 309 B (295.1 MiB) |

Where the short profile's ~103 bytes go:

- **One node: 80 bytes.** That is an 8-byte next pointer, two 32-byte `std::string` objects (with the 8-byte key and value stored inline), and an 8-byte cached hash code.
- **Bucket arrays: about 23 bytes per entry.** The final array is 1,447,153 buckets × 8 bytes = 11 MiB, which is 11.6 bytes per entry. Every smaller array allocated (and freed) during growth adds about the same again.
- The mirror-map benchmark confirms this split. Inserting 1M entries after `reserve(N)` requests exactly 80 bytes per insert, because the bucket array is allocated before the timed region.

For the medium profile, the key (33 bytes with its terminator) and the value (129 bytes) are separate heap blocks, giving 80 + 33 + 129 + buckets ≈ 265 bytes. The **fixed per-entry overhead of the container is about 100 bytes**, so for small data it is several times larger than the 16 bytes of payload.

The private-bytes figures are 15–20% higher than requested bytes. That is the Windows heap's per-block header and rounding (16-byte granularity).

### Memory is not returned to the operating system

The process-memory stages in section F of the baseline show the following, for short entries at 1,000,000:

| Stage | Private bytes Δ vs empty store |
|---|---:|
| after inserting 1,000,000 | +114.6 MiB |
| after deleting half | +114.6 MiB |
| after deleting all | +85.5 MiB |
| after re-inserting all | +114.5 MiB |
| after `clear()` | +88.8 MiB |
| after destroying the store | +77.8 MiB |

- **Freed nodes stay with the C runtime heap and are reused.** Re-inserting 1M entries after deleting them all grows private memory by only about 29 MiB, back to the same peak. This is not a leak: in the Phase 13 test, 20 fill/clear cycles peaked at the same working set as 1 cycle.
- **`remove()` and `clear()` do not shrink the bucket array.** After `clear()` the mirror map still has 1,447,153 buckets (11 MiB). libstdc++ keeps the array for reuse, and the standard allows this.
- Consequence: the memory footprint of a MiniRedis process is set by its *peak* number of entries, not its current number. A long-running process that once held 1M entries keeps about 80–90 MiB after clearing them.
- The process-memory stages are coarse and order-dependent. The harness runs the cases one after another in one process, and later cases reuse memory freed by earlier ones. For example, the medium 100,000 case grew by only 1.3 MiB because it reused memory the short 1M case had released to the heap. Only the first case of each run, and the requested-bytes column, are clean measurements.

## 4. Buckets, load factor and rehashing

From a mirror map with the same keys as `StorageEngine`, growing to 1,000,000 short entries. In Phase 14 the mirror was `std::unordered_map<std::string, std::string>`, the type `StorageEngine` used then; since Step 2 it maps to an `Entry`-sized value (value + 64-bit version). The re-run in Step 2 produced the same 17 rehashes and bucket counts, because growth depends only on the number of keys:

- **`max_load_factor()` is 1.0** (the standard default; `StorageEngine` does not change it).
- **17 rehashes** happen on the way to 1M entries. Each one at least doubles the bucket count, to the next prime in libstdc++'s table (13, 29, 59, 127, 257, 541, 1,109, 2,357, 5,087, 10,273, 20,753, 42,043, 85,229, 172,933, …, 1,447,153).
- **A rehash happens when size would exceed bucket_count × max_load_factor.** The load factor therefore oscillates between about 0.5 (just after a rehash) and 1.0 (just before one). At exactly 1,000,000 entries it is 0.691. On average a chain has fewer than one node, so lookups remain O(1).
- **A rehash re-links every node into a new bucket array.** It does not copy keys or values, because the hash codes are cached in the nodes. It is still O(N) work on random memory, concentrated in one `set` call.
  - The last rehash before 1M touches about 700,000 nodes. It appears as the 294 ms maximum batch in `set_new` at 1M.
  - In the mirror benchmark without `reserve()`, the maximum batch is 317 ms, against 2.6 ms with it.
- **Total rehash cost: with `reserve(N)` before inserting, 1M inserts take 354 [333] ns per insert, against 554 [516] ns without, about 35% faster in both runs.** The amortised cost is acceptable. The individual pauses (hundreds of milliseconds at the 1M scale) are the more noticeable effect.

`StorageEngine` has no way to reserve capacity, because there is no API for it. See [bottleneck_analysis.md](bottleneck_analysis.md) for whether adding one is worthwhile.

## 5. SIZE and CLEAR

- **`size()` costs about 1 ns at every store size**, from 0 to 1M entries. It returns a stored counter (`unordered_map::size()` is O(1)). The value (0.8–1.0 ns) is at the limit of what the batch method can resolve; the conclusion "constant and negligible" is not.
- **`clear()` is O(N) and costs 14–15 ns per entry up to 1,000 entries**, rising to 26 ns at 10,000, 55 ns at 100,000 and 113 ns at 1,000,000. Each entry's node must be freed individually (plus the key and value blocks for long strings), and at large sizes freeing walks cold memory. Clearing 1M entries takes 113 ms. `clear()` performs 0 allocations.

## 6. Workload patterns (100,000 preloaded entries, 200,000 operations)

| Pattern | GET / SET / DELETE | ns/op (run 1 [run 2]) | Allocations per op |
|---|---|---:|---:|
| read_heavy | 90 / 10 / 0 | 97 [101] | 0.05 |
| mixed | 50 / 30 / 20 | 163 [150] | 0.14 |
| delete_heavy | 20 / 20 / 60 | 147 [139] | 0.11 |
| write_heavy | 10 / 90 / 0 | 232 [192] | 0.30 |
| overwrite_hot (1,000 keys) | 0 / 100 / 0 | 25 [24] | 0.00 |

- Mixed workloads cost what their mix of individual operations predicts at this size; no interaction effect is visible.
- **Writes of new keys are the most expensive part of any workload**, because only those allocate. write_heavy is also the workload where the table grows past 100,000 entries and rehashes during the timed run.
- **A small working set is cheap regardless of operation.** Overwriting 1,000 hot keys costs 25 ns per `set`, the same as `set` overwrite on a 1,000-entry store. Store size only matters through the part of it that is actually touched.

## 7. Layers: where a command's time goes

Short commands, median ns per command (runs 1 and 2):

| Layer | ns per command | Allocations per command |
|---|---:|---:|
| `Parser::parse` of `SET key value` | 132 [121] | 1 (the arguments vector) |
| `Parser::parse` of `GET key` | 112 [114] | 1 (the arguments vector) |
| `CommandProcessor::execute` SET (new key) | 154 [154] | 1 (the node) |
| `CommandProcessor::execute` GET (hit) | 78 [79] | 0 |
| Parse + execute, alternating SET/GET | 233 [213] | 1.5 |
| Full `CLI::run` over in-memory string streams | 385 [344] | 1.5 |
| **Real executable, stdin/stdout redirected to files** | **5,210 [5,100]** | n/a |

- For short commands, parsing costs about as much as executing.
- `CLI::run` over string streams adds about 130–150 ns per command over parse + execute. That covers reading the line, writing the prompt and the response, and the flush call on a string stream, which is cheap.
- **The real executable spends about 5.2 µs per command, over 20× the in-process cost.** The difference is console I/O through `std::cin`/`std::cout`. In the default configuration, those are synchronised with C stdio, and `std::cout` is flushed after every prompt. [bottleneck_analysis.md](bottleneck_analysis.md) quantifies this.
  - *Update after Phase 14:* this figure is the baseline. Since the console I/O change in `main.cpp`, the real executable takes about 3.0 µs per command on the same machine ([comparison.md](benchmark_results/comparison.md#5-console-io-option-b)).
- For large values, parsing and execution scale with the value size because of copies. `parser_set` with a 4 KiB value makes 5 allocations and requests 8,292 bytes; `processor_get` makes 2 allocations and requests 8,194 bytes. Both are twice what a single copy would need. See [bottleneck_analysis.md](bottleneck_analysis.md).

## 8. Summary

- **Storage operations are fast, and the hash table behaves as designed**: O(1) operation count and a load factor that stays between 0.5 and 1.0. The costs that do grow come from the memory hierarchy, from allocation of strings longer than 15 bytes, and from copying large values.
- **Memory overhead is about 110 bytes per entry (110.8 measured for short entries since Step 2; about 103 in Phase 14) plus the heap blocks of long strings.** Memory is retained after deletion, so the footprint follows the peak number of entries.
- **Rehashing costs about 35% of total insert time when building a large store, plus occasional long pauses.** It can only be avoided with a reserve API, which `StorageEngine` doesn't have.
- **For the real program, console I/O dominates everything else by more than an order of magnitude.**
