# Baseline benchmark results (Phase 14, before any optimization)

This file records the performance of MiniRedis **before** any Phase 14 change to production code. It covers Steps 14.4 (SET/GET), 14.5 (DELETE/EXISTS) and 14.6 (SIZE/CLEAR), plus the profile, workload, layer, memory and executable sections defined in [benchmark_plan.md](../benchmark_plan.md).

## How it was produced

- Source: commit `7f3620a`, production code unmodified.
- Build: `cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release` (`-O3 -DNDEBUG`, project warnings, 0 warnings).
- Command: `build-release/benchmarks/miniredis_bench --exe build-release/MiniRedis.exe`, run **twice** back to back (about 50 s each), on an idle laptop on AC power with other applications open.
- Run 1 is reproduced in full below. Run 2 is used only for the A/A noise estimate.
- No verification failed in either run (every row says `ok`).

## Reading these numbers

- **The machine is a laptop with a hybrid CPU** (Intel i5-13500H: performance and efficiency cores, turbo boost). The OS chooses the core and frequency, and the harness cannot pin either. This is the main source of noise.
- **Two identical runs differed by a median of 6.5% per row**: mean 8.3%, 90th percentile 19.3%, worst 40.2%, over 115 timed rows. The full A/A table is at the end. **A difference smaller than about 20% in a single row is therefore not evidence of a change.** Comparisons in Step 14.10 use the same two-run method, and look at consistent direction across many rows rather than single values.
- The noisiest rows are the 100,000-entry storage rows (‑24% to ‑40%), the 100-entry rows (results of 8–20 ns, where one 100 ns timer tick is a large fraction), and `size` (≈1 ns per call, below what can be resolved meaningfully).
- **Allocation columns are deterministic.** `Allocs/op` and `Bytes/op` were identical in both runs for every row, so allocation changes are reliable evidence even when timing changes are not.
- Latency percentiles are per-batch averages over 256 operations, not single-operation latencies (the timer resolves 100 ns). `Max` is usually a batch that contained a rehash, a page fault, or an OS interruption.
- Results apply to this machine, compiler and standard library only (GCC 16.2 / libstdc++, Windows). Absolute numbers will differ elsewhere.

## Key observations (details in [performance_analysis.md](../performance_analysis.md))

| Operation (short profile, random order) | 1,000 entries | 1,000,000 entries |
|---|---:|---:|
| `set` new key | ≈ 90 ns | ≈ 610 ns |
| `set` overwrite | ≈ 28 ns | ≈ 228 ns |
| `get` hit | ≈ 24 ns | ≈ 190 ns |
| `get` miss | ≈ 15 ns | ≈ 141 ns |
| `remove` hit | ≈ 55 ns | ≈ 436 ns |
| `exists` hit | ≈ 21 ns | ≈ 174 ns |
| `size` | ≈ 1 ns at any size | |
| `clear` | ≈ 14 ns per entry (14 µs total) | ≈ 113 ns per entry (113 ms total) |

The 1,000,000-entry numbers are 6–10× the 1,000-entry numbers. The hash table is still O(1) in operation count; the growth comes from cache and TLB misses once the table no longer fits in cache. Real executable: 200,001 piped commands in ≈ 1.03 s, i.e. ≈ 5.2 µs per command, about 20× the in-process parse + execute cost (≈ 0.22 µs). This identifies terminal I/O as the dominant cost of the real program.

---

## Run 1 (full output)

### Environment and configuration

| Item | Value |
|---|---|
| Compiler | GCC 16.2.0 |
| Build type | Release |
| NDEBUG | defined |
| Platform | Windows |
| Physical RAM | 14076.9 MiB |
| Logical processors | 16 |
| Timer | `std::chrono::steady_clock`, smallest observed tick 100 ns, `now()` cost ≈ 27.0 ns |
| Run started (UTC) | 2026-12-19 05:59:59 |
| Repetitions | 1 warm-up + 7 measured (3 at 1,000,000 entries unless overridden) |
| Batch size | 256 operations |
| Seeds | access order 20240601, workloads 42 |
| Mode | full |

Throughput: operations ÷ pass time, median (min–max) over repetitions. Latency columns: per-batch ns/op pooled over repetitions (P50/P95/P99/Max), shown only with at least 20 batches. Allocs/op and Bytes/op: global `operator new` calls and requested bytes per operation.

### A. Basic storage operations (profile `short`, random order)

| Benchmark | Entries | Profile | Throughput (median, min–max) | ns/op (median) | P50 | P95 | P99 | Max | Allocs/op | Bytes/op | Status |
|---|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| set_new | 100 | short | 16.67 M/s (9.90 M–17.54 M) | 60.0 | n/a | n/a | n/a | n/a | 1.04 | 98.2 | ok |
| set_new | 1,000 | short | 10.66 M/s (10.07 M–12.20 M) | 93.8 | 87.5 | 117.2 | 123.0 | 123.0 | 1.01 | 97.1 | ok |
| set_new | 10,000 | short | 7.63 M/s (7.19 M–8.11 M) | 131.1 | 102.3 | 262.5 | 377.0 | 441.4 | 1.00 | 95.9 | ok |
| set_new | 100,000 | short | 2.50 M/s (1.80 M–3.79 M) | 400.7 | 264.8 | 642.6 | 1751.2 | 34048.8 | 1.00 | 107.3 | ok |
| set_new | 1,000,000 | short | 1.61 M/s (1.58 M–1.69 M) | 621.0 | 480.5 | 703.9 | 878.5 | 293733.6 | 1.00 | 102.8 | ok |
| set_overwrite | 100 | short | 47.62 M/s (40.00 M–47.62 M) | 21.0 | n/a | n/a | n/a | n/a | 0.00 | 0.0 | ok |
| set_overwrite | 1,000 | short | 37.04 M/s (28.65 M–38.17 M) | 27.0 | 27.3 | 35.9 | 42.2 | 42.2 | 0.00 | 0.0 | ok |
| set_overwrite | 10,000 | short | 18.79 M/s (17.26 M–20.08 M) | 53.2 | 52.7 | 64.1 | 80.1 | 134.0 | 0.00 | 0.0 | ok |
| set_overwrite | 100,000 | short | 8.47 M/s (6.41 M–9.23 M) | 118.1 | 116.4 | 188.7 | 239.5 | 1027.0 | 0.00 | 0.0 | ok |
| set_overwrite | 1,000,000 | short | 4.31 M/s (4.00 M–4.40 M) | 231.9 | 217.2 | 325.4 | 581.2 | 3050.4 | 0.00 | 0.0 | ok |
| get_hit | 100 | short | 62.50 M/s (50.00 M–66.67 M) | 16.0 | n/a | n/a | n/a | n/a | 0.00 | 0.0 | ok |
| get_hit | 1,000 | short | 43.67 M/s (32.26 M–46.08 M) | 22.9 | 22.7 | 27.6 | 54.7 | 54.7 | 0.00 | 0.0 | ok |
| get_hit | 10,000 | short | 26.87 M/s (18.45 M–27.38 M) | 37.2 | 37.1 | 51.2 | 118.4 | 187.1 | 0.00 | 0.0 | ok |
| get_hit | 100,000 | short | 10.56 M/s (8.89 M–11.02 M) | 94.7 | 93.0 | 128.5 | 194.1 | 509.8 | 0.00 | 0.0 | ok |
| get_hit | 1,000,000 | short | 5.16 M/s (4.99 M–5.28 M) | 193.9 | 181.2 | 239.1 | 409.4 | 2649.6 | 0.00 | 0.0 | ok |
| get_miss | 100 | short | 125.00 M/s (66.67 M–125.00 M) | 8.0 | n/a | n/a | n/a | n/a | 0.00 | 0.0 | ok |
| get_miss | 1,000 | short | 57.47 M/s (36.50 M–60.61 M) | 17.4 | 18.4 | 26.6 | 30.9 | 30.9 | 0.00 | 0.0 | ok |
| get_miss | 10,000 | short | 33.28 M/s (18.98 M–34.08 M) | 30.1 | 29.7 | 47.3 | 52.3 | 645.3 | 0.00 | 0.0 | ok |
| get_miss | 100,000 | short | 10.17 M/s (7.97 M–11.77 M) | 98.3 | 92.6 | 155.5 | 268.4 | 2343.1 | 0.00 | 0.0 | ok |
| get_miss | 1,000,000 | short | 7.00 M/s (5.71 M–7.15 M) | 142.9 | 138.3 | 194.5 | 316.4 | 2240.2 | 0.00 | 0.0 | ok |
| delete_hit | 100 | short | 26.32 M/s (17.86 M–27.78 M) | 38.0 | n/a | n/a | n/a | n/a | 0.00 | 0.0 | ok |
| delete_hit | 1,000 | short | 18.94 M/s (18.35 M–20.33 M) | 52.8 | 42.6 | 90.1 | 91.4 | 91.4 | 0.00 | 0.0 | ok |
| delete_hit | 10,000 | short | 12.56 M/s (8.48 M–12.86 M) | 79.6 | 71.5 | 194.1 | 4237.5 | 4425.0 | 0.00 | 0.0 | ok |
| delete_hit | 100,000 | short | 4.99 M/s (4.33 M–5.77 M) | 200.3 | 177.0 | 315.2 | 447.7 | 7036.2 | 0.00 | 0.0 | ok |
| delete_hit | 1,000,000 | short | 2.19 M/s (2.12 M–2.20 M) | 456.9 | 427.0 | 614.5 | 982.8 | 23671.9 | 0.00 | 0.0 | ok |
| delete_miss | 100 | short | 100.00 M/s (55.56 M–100.00 M) | 10.0 | n/a | n/a | n/a | n/a | 0.00 | 0.0 | ok |
| delete_miss | 1,000 | short | 57.47 M/s (38.31 M–64.52 M) | 17.4 | 17.2 | 25.4 | 28.1 | 28.1 | 0.00 | 0.0 | ok |
| delete_miss | 10,000 | short | 22.86 M/s (15.03 M–23.87 M) | 43.7 | 43.4 | 62.9 | 85.2 | 492.6 | 0.00 | 0.0 | ok |
| delete_miss | 100,000 | short | 15.52 M/s (12.62 M–16.66 M) | 64.4 | 63.3 | 84.8 | 101.2 | 369.5 | 0.00 | 0.0 | ok |
| delete_miss | 1,000,000 | short | 6.97 M/s (6.93 M–7.22 M) | 143.4 | 137.1 | 162.1 | 218.8 | 1971.1 | 0.00 | 0.0 | ok |
| exists_hit | 100 | short | 66.67 M/s (52.63 M–76.92 M) | 15.0 | n/a | n/a | n/a | n/a | 0.00 | 0.0 | ok |
| exists_hit | 1,000 | short | 50.51 M/s (41.49 M–54.95 M) | 19.8 | 19.0 | 23.8 | 24.6 | 24.6 | 0.00 | 0.0 | ok |
| exists_hit | 10,000 | short | 31.56 M/s (30.09 M–32.28 M) | 31.7 | 31.2 | 34.4 | 43.8 | 64.8 | 0.00 | 0.0 | ok |
| exists_hit | 100,000 | short | 11.80 M/s (8.87 M–13.63 M) | 84.7 | 69.9 | 144.9 | 316.8 | 2111.3 | 0.00 | 0.0 | ok |
| exists_hit | 1,000,000 | short | 5.83 M/s (5.79 M–5.90 M) | 171.4 | 164.1 | 195.7 | 299.6 | 1413.3 | 0.00 | 0.0 | ok |
| exists_miss | 100 | short | 125.00 M/s (62.50 M–125.00 M) | 8.0 | n/a | n/a | n/a | n/a | 0.00 | 0.0 | ok |
| exists_miss | 1,000 | short | 78.74 M/s (46.30 M–84.75 M) | 12.7 | 12.5 | 21.1 | 23.8 | 23.8 | 0.00 | 0.0 | ok |
| exists_miss | 10,000 | short | 31.91 M/s (31.56 M–32.38 M) | 31.3 | 30.9 | 33.2 | 34.4 | 53.1 | 0.00 | 0.0 | ok |
| exists_miss | 100,000 | short | 19.28 M/s (13.94 M–21.07 M) | 51.9 | 48.4 | 84.4 | 106.2 | 375.8 | 0.00 | 0.0 | ok |
| exists_miss | 1,000,000 | short | 7.44 M/s (7.33 M–7.49 M) | 134.4 | 128.1 | 160.2 | 231.6 | 1459.8 | 0.00 | 0.0 | ok |

### B. SIZE and CLEAR (profile `short`)

`size`: 1,000,000 calls per repetition on a store of the given size.

| Benchmark | Entries | Profile | Throughput (median, min–max) | ns/op (median) | P50 | P95 | P99 | Max | Allocs/op | Bytes/op | Status |
|---|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| size | 0 | short | 970.50 M/s (917.09 M–1129.05 M) | 1.0 | 0.8 | 1.2 | 1.2 | 237.5 | 0.00 | 0.0 | ok |
| size | 100 | short | 974.47 M/s (796.05 M–1005.03 M) | 1.0 | 0.8 | 1.2 | 1.6 | 53.9 | 0.00 | 0.0 | ok |
| size | 10,000 | short | 996.21 M/s (883.70 M–1009.49 M) | 1.0 | 0.8 | 1.2 | 1.2 | 417.2 | 0.00 | 0.0 | ok |
| size | 1,000,000 | short | 1227.60 M/s (1041.12 M–1232.13 M) | 0.8 | 0.8 | 0.8 | 0.8 | 269.9 | 0.00 | 0.0 | ok |

`clear`: one timed `clear()` per repetition. The store is refilled outside the timer before each one, so an empty store is never measured. ns/op is per `clear()` call; ns per entry is shown separately.

| Benchmark | Entries | Repetitions | ns per clear (median) | min | max | ns per entry (median) | Allocs per clear | Status |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| clear | 100 | 31 | 1500 | 1400 | 1800 | 15.00 | 0.0 | ok |
| clear | 1,000 | 31 | 14200 | 13900 | 15000 | 14.20 | 0.0 | ok |
| clear | 10,000 | 31 | 256700 | 160400 | 350800 | 25.67 | 0.0 | ok |
| clear | 100,000 | 7 | 5464900 | 4130900 | 7007600 | 54.65 | 0.0 | ok |
| clear | 1,000,000 | 3 | 113126900 | 112297900 | 116440200 | 113.13 | 0.0 | ok |

### C. Key and value sizes (random order)

| Benchmark | Entries | Profile | Throughput (median, min–max) | ns/op (median) | P50 | P95 | P99 | Max | Allocs/op | Bytes/op | Status |
|---|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| set_new | 1,000 | medium | 6.66 M/s (3.74 M–6.95 M) | 150.2 | 151.2 | 304.7 | 328.9 | 328.9 | 3.01 | 259.1 | ok |
| set_overwrite | 1,000 | medium | 21.23 M/s (6.92 M–23.36 M) | 47.1 | 46.9 | 114.5 | 338.3 | 338.3 | 0.00 | 0.0 | ok |
| get_hit | 1,000 | medium | 11.05 M/s (10.30 M–11.21 M) | 90.5 | 89.7 | 92.6 | 116.4 | 116.4 | 1.00 | 129.0 | ok |
| get_miss | 1,000 | medium | 50.51 M/s (34.72 M–52.63 M) | 19.8 | 19.5 | 28.9 | 31.2 | 31.2 | 0.00 | 0.0 | ok |
| delete_hit | 1,000 | medium | 10.37 M/s (6.38 M–10.80 M) | 96.4 | 95.3 | 292.2 | 367.7 | 367.7 | 0.00 | 0.0 | ok |
| exists_hit | 1,000 | medium | 39.68 M/s (34.72 M–40.49 M) | 25.2 | 25.0 | 27.7 | 30.9 | 30.9 | 0.00 | 0.0 | ok |
| set_new | 10,000 | medium | 3.19 M/s (2.88 M–3.83 M) | 313.2 | 246.9 | 548.8 | 1401.2 | 2249.2 | 3.00 | 257.9 | ok |
| set_overwrite | 10,000 | medium | 8.55 M/s (5.88 M–10.43 M) | 117.0 | 110.5 | 177.0 | 504.7 | 1222.7 | 0.00 | 0.0 | ok |
| get_hit | 10,000 | medium | 6.42 M/s (5.25 M–6.46 M) | 155.8 | 155.9 | 178.9 | 340.6 | 403.9 | 1.00 | 129.0 | ok |
| get_miss | 10,000 | medium | 21.58 M/s (20.15 M–21.93 M) | 46.3 | 46.5 | 50.0 | 66.8 | 82.4 | 0.00 | 0.0 | ok |
| delete_hit | 10,000 | medium | 5.35 M/s (3.42 M–6.16 M) | 187.0 | 180.9 | 311.3 | 1327.7 | 19000.0 | 0.00 | 0.0 | ok |
| exists_hit | 10,000 | medium | 19.37 M/s (14.29 M–19.96 M) | 51.6 | 51.2 | 61.7 | 198.4 | 560.9 | 0.00 | 0.0 | ok |
| set_new | 100,000 | medium | 1.33 M/s (1.30 M–1.38 M) | 750.9 | 637.1 | 1049.6 | 1966.0 | 20140.2 | 3.00 | 269.3 | ok |
| set_overwrite | 100,000 | medium | 2.64 M/s (2.48 M–2.75 M) | 378.8 | 360.9 | 495.3 | 766.4 | 2445.3 | 0.00 | 0.0 | ok |
| get_hit | 100,000 | medium | 1.42 M/s (1.21 M–1.49 M) | 704.5 | 694.5 | 927.3 | 1086.7 | 2898.0 | 1.00 | 129.0 | ok |
| get_miss | 100,000 | medium | 7.33 M/s (6.13 M–9.19 M) | 136.5 | 122.7 | 193.0 | 301.6 | 2087.9 | 0.00 | 0.0 | ok |
| delete_hit | 100,000 | medium | 1.40 M/s (1.25 M–1.44 M) | 715.6 | 675.0 | 912.5 | 1682.4 | 17306.2 | 0.00 | 0.0 | ok |
| exists_hit | 100,000 | medium | 4.99 M/s (4.61 M–5.36 M) | 200.3 | 192.2 | 252.7 | 405.1 | 2105.1 | 0.00 | 0.0 | ok |
| set_new | 1,000 | long_key | 4.70 M/s (3.79 M–4.86 M) | 212.6 | 210.9 | 263.3 | 301.2 | 301.2 | 3.01 | 371.1 | ok |
| set_overwrite | 1,000 | long_key | 9.66 M/s (9.43 M–10.38 M) | 103.5 | 102.6 | 109.4 | 111.7 | 111.7 | 0.00 | 0.0 | ok |
| get_hit | 1,000 | long_key | 6.35 M/s (5.87 M–6.37 M) | 157.4 | 157.4 | 161.2 | 201.2 | 201.2 | 1.00 | 17.0 | ok |
| get_miss | 1,000 | long_key | 12.35 M/s (12.06 M–12.47 M) | 81.0 | 80.9 | 83.6 | 84.5 | 84.5 | 0.00 | 0.0 | ok |
| delete_hit | 1,000 | long_key | 5.31 M/s (3.10 M–5.46 M) | 188.5 | 190.1 | 482.4 | 771.1 | 771.1 | 0.00 | 0.0 | ok |
| exists_hit | 1,000 | long_key | 10.04 M/s (8.90 M–10.79 M) | 99.6 | 97.0 | 113.8 | 145.3 | 145.3 | 0.00 | 0.0 | ok |
| set_new | 10,000 | long_key | 2.95 M/s (2.58 M–3.48 M) | 339.4 | 313.3 | 507.8 | 606.2 | 641.8 | 3.00 | 369.9 | ok |
| set_overwrite | 10,000 | long_key | 5.83 M/s (3.75 M–6.60 M) | 171.5 | 167.2 | 278.1 | 340.2 | 680.9 | 0.00 | 0.0 | ok |
| get_hit | 10,000 | long_key | 4.02 M/s (2.55 M–4.66 M) | 248.6 | 231.2 | 441.0 | 554.7 | 852.0 | 1.00 | 17.0 | ok |
| get_miss | 10,000 | long_key | 10.02 M/s (9.80 M–10.11 M) | 99.8 | 99.2 | 103.5 | 127.0 | 130.9 | 0.00 | 0.0 | ok |
| delete_hit | 10,000 | long_key | 3.51 M/s (2.85 M–3.87 M) | 284.7 | 282.4 | 428.9 | 1406.2 | 19862.5 | 0.00 | 0.0 | ok |
| exists_hit | 10,000 | long_key | 6.63 M/s (5.17 M–7.21 M) | 150.9 | 154.3 | 192.2 | 232.4 | 427.0 | 0.00 | 0.0 | ok |
| set_new | 100,000 | long_key | 1.27 M/s (1.18 M–1.50 M) | 786.8 | 645.3 | 1062.5 | 2355.5 | 31410.2 | 3.00 | 381.3 | ok |
| set_overwrite | 100,000 | long_key | 1.82 M/s (1.76 M–1.89 M) | 550.9 | 534.4 | 670.3 | 985.2 | 1969.5 | 0.00 | 0.0 | ok |
| get_hit | 100,000 | long_key | 1.19 M/s (1.16 M–1.20 M) | 840.8 | 821.1 | 996.5 | 1401.2 | 2467.2 | 1.00 | 17.0 | ok |
| get_miss | 100,000 | long_key | 2.89 M/s (2.80 M–3.13 M) | 345.8 | 324.6 | 393.4 | 632.8 | 1778.9 | 0.00 | 0.0 | ok |
| delete_hit | 100,000 | long_key | 1.24 M/s (1.20 M–1.26 M) | 806.9 | 789.5 | 983.2 | 1436.7 | 4209.4 | 0.00 | 0.0 | ok |
| exists_hit | 100,000 | long_key | 1.95 M/s (1.89 M–1.98 M) | 511.8 | 498.8 | 596.5 | 887.1 | 1836.3 | 0.00 | 0.0 | ok |
| set_new | 1,000 | large_value | 2.27 M/s (1.64 M–2.32 M) | 440.5 | 437.5 | 618.1 | 641.0 | 641.0 | 3.01 | 4211.1 | ok |
| set_overwrite | 1,000 | large_value | 2.67 M/s (1.85 M–2.73 M) | 374.6 | 370.7 | 555.9 | 618.4 | 618.4 | 0.00 | 0.0 | ok |
| get_hit | 1,000 | large_value | 3.69 M/s (2.88 M–4.07 M) | 271.3 | 249.1 | 361.3 | 373.4 | 373.4 | 1.00 | 4097.0 | ok |
| get_miss | 1,000 | large_value | 35.46 M/s (11.98 M–53.48 M) | 28.2 | 27.3 | 174.2 | 253.5 | 253.5 | 0.00 | 0.0 | ok |
| delete_hit | 1,000 | large_value | 7.51 M/s (6.51 M–7.63 M) | 133.1 | 135.5 | 170.3 | 182.8 | 182.8 | 0.00 | 0.0 | ok |
| exists_hit | 1,000 | large_value | 42.92 M/s (37.31 M–45.05 M) | 23.3 | 22.7 | 26.7 | 27.7 | 27.7 | 0.00 | 0.0 | ok |
| set_new | 10,000 | large_value | 1.21 M/s (1.04 M–1.26 M) | 823.8 | 780.5 | 1553.1 | 1812.5 | 2303.9 | 3.00 | 4209.9 | ok |
| set_overwrite | 10,000 | large_value | 1.41 M/s (1.21 M–1.56 M) | 707.7 | 694.1 | 915.6 | 1014.5 | 1066.0 | 0.00 | 0.0 | ok |
| get_hit | 10,000 | large_value | 1.90 M/s (1.44 M–2.00 M) | 526.1 | 518.8 | 809.8 | 919.5 | 1251.6 | 1.00 | 4097.0 | ok |
| get_miss | 10,000 | large_value | 28.19 M/s (26.87 M–28.70 M) | 35.5 | 35.5 | 38.3 | 40.2 | 59.4 | 0.00 | 0.0 | ok |
| delete_hit | 10,000 | large_value | 2.92 M/s (2.59 M–3.46 M) | 342.6 | 284.4 | 570.3 | 15637.5 | 18975.0 | 0.00 | 0.0 | ok |
| exists_hit | 10,000 | large_value | 23.75 M/s (23.20 M–23.92 M) | 42.1 | 41.8 | 44.1 | 52.0 | 69.5 | 0.00 | 0.0 | ok |

### D. Workload patterns (profile `short`)

Store preloaded with 100,000 entries; 200,000 pre-generated operations over 200,000 candidate keys (about half of lookups miss). Entries = preloaded size.

| Benchmark | Entries | Profile | Throughput (median, min–max) | ns/op (median) | P50 | P95 | P99 | Max | Allocs/op | Bytes/op | Status |
|---|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| read_heavy | 100,000 | short | 10.28 M/s (8.84 M–11.11 M) | 97.3 | 94.9 | 136.3 | 189.1 | 887.9 | 0.05 | 3.9 | ok |
| write_heavy | 100,000 | short | 4.32 M/s (4.05 M–4.45 M) | 231.5 | 216.4 | 345.3 | 593.4 | 2593.0 | 0.30 | 23.7 | ok |
| mixed | 100,000 | short | 6.14 M/s (5.81 M–6.60 M) | 163.0 | 153.1 | 202.0 | 337.9 | 2229.3 | 0.14 | 11.5 | ok |
| delete_heavy | 100,000 | short | 6.79 M/s (6.44 M–7.07 M) | 147.4 | 138.7 | 184.8 | 295.3 | 2294.9 | 0.11 | 9.2 | ok |
| overwrite_hot (1,000 keys) | 1,000 | short | 40.67 M/s (39.20 M–42.85 M) | 24.6 | 24.2 | 27.0 | 35.5 | 462.5 | 0.00 | 0.0 | ok |
| get_sequential | 100,000 | short | 19.39 M/s (13.63 M–26.06 M) | 51.6 | 45.3 | 80.1 | 119.9 | 885.2 | 0.00 | 0.0 | ok |
| get_random | 100,000 | short | 11.86 M/s (10.21 M–16.02 M) | 84.3 | 68.0 | 131.6 | 203.9 | 2439.5 | 0.00 | 0.0 | ok |

### E. Layer benchmarks (no terminal I/O)

Entries = number of commands per repetition.

| Benchmark | Entries | Profile | Throughput (median, min–max) | ns/op (median) | P50 | P95 | P99 | Max | Allocs/op | Bytes/op | Status |
|---|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| parser_set | 100,000 | short | 7.60 M/s (6.83 M–8.26 M) | 131.6 | 122.3 | 151.2 | 389.1 | 2178.1 | 1.00 | 64.0 | ok |
| parser_get | 100,000 | short | 8.91 M/s (8.38 M–9.99 M) | 112.3 | 107.0 | 123.4 | 200.4 | 1244.5 | 1.00 | 32.0 | ok |
| parser_set | 10,000 | large_value | 1.40 M/s (1.34 M–1.64 M) | 715.8 | 642.6 | 834.0 | 1178.9 | 1452.0 | 5.00 | 8292.0 | ok |
| processor_set | 100,000 | short | 6.48 M/s (5.92 M–6.94 M) | 154.2 | 104.7 | 191.0 | 555.5 | 13305.5 | 1.00 | 107.3 | ok |
| processor_get | 100,000 | short | 12.77 M/s (11.66 M–14.59 M) | 78.3 | 73.0 | 112.1 | 130.5 | 502.3 | 0.00 | 0.0 | ok |
| processor_get | 10,000 | large_value | 1.68 M/s (1.45 M–1.75 M) | 596.4 | 587.5 | 778.9 | 920.3 | 1090.6 | 2.00 | 8194.0 | ok |
| stack_set_get (parse+execute) | 200,000 | short | 4.29 M/s (3.84 M–4.73 M) | 233.0 | 191.4 | 297.3 | 639.5 | 24955.5 | 1.50 | 101.6 | ok |
| cli_in_memory (streams) | 200,000 | short | 2.60 M/s (2.28 M–2.82 M) | 384.7 | n/a | n/a | n/a | n/a | 1.50 | 101.6 | ok |

### F. Memory and hash-table behaviour

Private bytes = Windows `PrivateUsage` of this process (includes the benchmark's own datasets and allocator caching). Requested bytes = bytes passed to `operator new` (excludes allocator headers and alignment).

| Profile | Entries | Stage | Private bytes | Δ vs empty store | Requested bytes per entry (insert) | Allocs per entry (insert) |
|---|---:|---|---:|---:|---:|---:|
| short | 100,000 | empty store | 16.9 MiB | 0 B |  |  |
| short | 100,000 | after inserting all | 31.7 MiB | 14.8 MiB | 107.3 B | 1.00 |
| short | 100,000 | after deleting half | 31.7 MiB | 14.8 MiB |  |  |
| short | 100,000 | after deleting all | 31.7 MiB | 14.8 MiB |  |  |
| short | 100,000 | after re-inserting all | 32.1 MiB | 15.2 MiB |  |  |
| short | 100,000 | after clear() | 32.9 MiB | 15.9 MiB |  |  |
| short | 100,000 | after destroying store | 31.5 MiB | 14.6 MiB |  |  |
| short | 1,000,000 | empty store | 134.0 MiB | 0 B |  |  |
| short | 1,000,000 | after inserting all | 248.7 MiB | 114.6 MiB | 102.8 B | 1.00 |
| short | 1,000,000 | after deleting half | 248.7 MiB | 114.6 MiB |  |  |
| short | 1,000,000 | after deleting all | 219.5 MiB | 85.5 MiB |  |  |
| short | 1,000,000 | after re-inserting all | 248.5 MiB | 114.5 MiB |  |  |
| short | 1,000,000 | after clear() | 222.9 MiB | 88.8 MiB |  |  |
| short | 1,000,000 | after destroying store | 211.8 MiB | 77.8 MiB |  |  |
| medium | 100,000 | empty store | 94.4 MiB | 0 B |  |  |
| medium | 100,000 | after inserting all | 95.7 MiB | 1.3 MiB | 269.3 B | 3.00 |
| medium | 100,000 | after deleting half | 95.7 MiB | 1.3 MiB |  |  |
| medium | 100,000 | after deleting all | 95.7 MiB | 1.3 MiB |  |  |
| medium | 100,000 | after re-inserting all | 95.7 MiB | 1.3 MiB |  |  |
| medium | 100,000 | after clear() | 95.7 MiB | 1.3 MiB |  |  |
| medium | 100,000 | after destroying store | 94.4 MiB | 0 B |  |  |
| medium | 1,000,000 | empty store | 514.6 MiB | 0 B |  |  |
| medium | 1,000,000 | after inserting all | 809.8 MiB | 295.1 MiB | 264.8 B | 3.00 |
| medium | 1,000,000 | after deleting half | 809.8 MiB | 295.1 MiB |  |  |
| medium | 1,000,000 | after deleting all | 719.0 MiB | 204.4 MiB |  |  |
| medium | 1,000,000 | after re-inserting all | 824.9 MiB | 310.3 MiB |  |  |
| medium | 1,000,000 | after clear() | 796.7 MiB | 282.1 MiB |  |  |
| medium | 1,000,000 | after destroying store | 785.7 MiB | 271.0 MiB |  |  |

#### Hash-table growth (mirror `std::unordered_map<std::string, std::string>`, 1,000,000 `short` entries)

| Rehash # | Size when it happened | Buckets before | Buckets after |
|---:|---:|---:|---:|
| 1 | 1 | 1 | 13 |
| 2 | 14 | 13 | 29 |
| 3 | 30 | 29 | 59 |
| 4 | 60 | 59 | 127 |
| 5 | 128 | 127 | 257 |
| 6 | 258 | 257 | 541 |
| 7 | 542 | 541 | 1,109 |
| 8 | 1,110 | 1,109 | 2,357 |
| 9 | 2,358 | 2,357 | 5,087 |
| 10 | 5,088 | 5,087 | 10,273 |
| 11 | 10,274 | 10,273 | 20,753 |
| 12 | 20,754 | 20,753 | 42,043 |
| 13 | 42,044 | 42,043 | 85,229 |
| 14 | 85,230 | 85,229 | 172,933 |
| 15 | 172,934 | 172,933 | 351,061 |
| 16 | 351,062 | 351,061 | 712,697 |
| 17 | 712,698 | 712,697 | 1,447,153 |

Final: 1,000,000 entries, 1,447,153 buckets, load factor 0.691, max_load_factor 1.0, 17 rehashes. Bucket array ≈ 11.0 MiB.
After `clear()`: 1,447,153 buckets (libstdc++ keeps the bucket array).

#### Rehash cost: inserting 1,000,000 entries into the mirror map with and without `reserve()`

| Benchmark | Entries | Profile | Throughput (median, min–max) | ns/op (median) | P50 | P95 | P99 | Max | Allocs/op | Bytes/op | Status |
|---|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| mirror_insert (no reserve) | 1,000,000 | short | 1.81 M/s (1.69 M–1.97 M) | 553.8 | 405.1 | 639.1 | 835.2 | 316684.4 | 1.00 | 102.8 | ok |
| mirror_insert (reserve(N) first) | 1,000,000 | short | 2.83 M/s (2.75 M–2.92 M) | 353.7 | 337.5 | 520.3 | 692.6 | 2621.9 | 1.00 | 80.0 | ok |

### G. Real executable (process start + stdin/stdout through files)

`200,001` commands (100,000 SET, 100,000 GET, EXIT); 5 repetitions after 1 warm-up; wall time including process start.

| Benchmark | Commands | Wall time (median) | min | max | Commands/s (median) | µs per command | Status |
|---|---:|---:|---:|---:|---:|---:|---|
| executable_piped | 200,001 | 1.042 s | 0.996 s | 1.137 s | 191.9 K/s | 5.21 | ok |

---

## A/A noise: run 1 versus run 2 (identical code and binary)

Value compared: median ns/op (sections A–F), ns per `clear()` call (B, clear), wall seconds (G). Difference = (run 2 − run 1) / run 1.

| Section | Benchmark | Entries | Profile | Run 1 | Run 2 | Difference |
|---|---|---:|---|---:|---:|---:|
| A | set_new | 100 | short | 60.00 | 66.00 | +10.0% |
| A | set_new | 1,000 | short | 93.80 | 89.40 | -4.7% |
| A | set_new | 10,000 | short | 131.10 | 130.60 | -0.4% |
| A | set_new | 100,000 | short | 400.70 | 275.60 | -31.2% |
| A | set_new | 1,000,000 | short | 621.00 | 602.60 | -3.0% |
| A | set_overwrite | 100 | short | 21.00 | 21.00 | +0.0% |
| A | set_overwrite | 1,000 | short | 27.00 | 29.30 | +8.5% |
| A | set_overwrite | 10,000 | short | 53.20 | 44.80 | -15.8% |
| A | set_overwrite | 100,000 | short | 118.10 | 111.40 | -5.7% |
| A | set_overwrite | 1,000,000 | short | 231.90 | 223.30 | -3.7% |
| A | get_hit | 100 | short | 16.00 | 20.00 | +25.0% |
| A | get_hit | 1,000 | short | 22.90 | 25.90 | +13.1% |
| A | get_hit | 10,000 | short | 37.20 | 37.00 | -0.5% |
| A | get_hit | 100,000 | short | 94.70 | 65.10 | -31.3% |
| A | get_hit | 1,000,000 | short | 193.90 | 187.60 | -3.2% |
| A | get_miss | 100 | short | 8.00 | 8.00 | +0.0% |
| A | get_miss | 1,000 | short | 17.40 | 12.80 | -26.4% |
| A | get_miss | 10,000 | short | 30.10 | 30.40 | +1.0% |
| A | get_miss | 100,000 | short | 98.30 | 58.80 | -40.2% |
| A | get_miss | 1,000,000 | short | 142.90 | 138.90 | -2.8% |
| A | delete_hit | 100 | short | 38.00 | 41.00 | +7.9% |
| A | delete_hit | 1,000 | short | 52.80 | 56.90 | +7.8% |
| A | delete_hit | 10,000 | short | 79.60 | 79.80 | +0.3% |
| A | delete_hit | 100,000 | short | 200.30 | 150.80 | -24.7% |
| A | delete_hit | 1,000,000 | short | 456.90 | 415.30 | -9.1% |
| A | delete_miss | 100 | short | 10.00 | 10.00 | +0.0% |
| A | delete_miss | 1,000 | short | 17.40 | 15.20 | -12.6% |
| A | delete_miss | 10,000 | short | 43.70 | 34.00 | -22.2% |
| A | delete_miss | 100,000 | short | 64.40 | 60.70 | -5.7% |
| A | delete_miss | 1,000,000 | short | 143.40 | 143.10 | -0.2% |
| A | exists_hit | 100 | short | 15.00 | 16.00 | +6.7% |
| A | exists_hit | 1,000 | short | 19.80 | 22.10 | +11.6% |
| A | exists_hit | 10,000 | short | 31.70 | 38.60 | +21.8% |
| A | exists_hit | 100,000 | short | 84.70 | 83.40 | -1.5% |
| A | exists_hit | 1,000,000 | short | 171.40 | 176.20 | +2.8% |
| A | exists_miss | 100 | short | 8.00 | 9.00 | +12.5% |
| A | exists_miss | 1,000 | short | 12.70 | 12.70 | +0.0% |
| A | exists_miss | 10,000 | short | 31.30 | 30.30 | -3.2% |
| A | exists_miss | 100,000 | short | 51.90 | 61.90 | +19.3% |
| A | exists_miss | 1,000,000 | short | 134.40 | 136.90 | +1.9% |
| B | size | 0 | short | 1.00 | 0.90 | -10.0% |
| B | size | 100 | short | 1.00 | 1.10 | +10.0% |
| B | size | 10,000 | short | 1.00 | 1.10 | +10.0% |
| B | size | 1,000,000 | short | 0.80 | 1.00 | +25.0% |
| B | clear | 100 | short | 1500.00 | 1500.00 | +0.0% |
| B | clear | 1,000 | short | 14200.00 | 14100.00 | -0.7% |
| B | clear | 10,000 | short | 256700.00 | 260800.00 | +1.6% |
| B | clear | 100,000 | short | 5464900.00 | 4874900.00 | -10.8% |
| B | clear | 1,000,000 | short | 113126900.00 | 111502900.00 | -1.4% |
| C | set_new | 1,000 | medium | 150.20 | 150.00 | -0.1% |
| C | set_overwrite | 1,000 | medium | 47.10 | 51.30 | +8.9% |
| C | get_hit | 1,000 | medium | 90.50 | 94.30 | +4.2% |
| C | get_miss | 1,000 | medium | 19.80 | 19.80 | +0.0% |
| C | delete_hit | 1,000 | medium | 96.40 | 113.20 | +17.4% |
| C | exists_hit | 1,000 | medium | 25.20 | 29.60 | +17.5% |
| C | set_new | 10,000 | medium | 313.20 | 262.60 | -16.2% |
| C | set_overwrite | 10,000 | medium | 117.00 | 133.20 | +13.8% |
| C | get_hit | 10,000 | medium | 155.80 | 187.40 | +20.3% |
| C | get_miss | 10,000 | medium | 46.30 | 51.10 | +10.4% |
| C | delete_hit | 10,000 | medium | 187.00 | 212.80 | +13.8% |
| C | exists_hit | 10,000 | medium | 51.60 | 55.40 | +7.4% |
| C | set_new | 100,000 | medium | 750.90 | 769.30 | +2.5% |
| C | set_overwrite | 100,000 | medium | 378.80 | 369.60 | -2.4% |
| C | get_hit | 100,000 | medium | 704.50 | 663.00 | -5.9% |
| C | get_miss | 100,000 | medium | 136.50 | 119.50 | -12.5% |
| C | delete_hit | 100,000 | medium | 715.60 | 667.40 | -6.7% |
| C | exists_hit | 100,000 | medium | 200.30 | 188.20 | -6.0% |
| C | set_new | 1,000 | long_key | 212.60 | 214.90 | +1.1% |
| C | set_overwrite | 1,000 | long_key | 103.50 | 110.20 | +6.5% |
| C | get_hit | 1,000 | long_key | 157.40 | 177.00 | +12.5% |
| C | get_miss | 1,000 | long_key | 81.00 | 83.70 | +3.3% |
| C | delete_hit | 1,000 | long_key | 188.50 | 190.90 | +1.3% |
| C | exists_hit | 1,000 | long_key | 99.60 | 96.50 | -3.1% |
| C | set_new | 10,000 | long_key | 339.40 | 312.60 | -7.9% |
| C | set_overwrite | 10,000 | long_key | 171.50 | 182.60 | +6.5% |
| C | get_hit | 10,000 | long_key | 248.60 | 226.30 | -9.0% |
| C | get_miss | 10,000 | long_key | 99.80 | 99.10 | -0.7% |
| C | delete_hit | 10,000 | long_key | 284.70 | 290.70 | +2.1% |
| C | exists_hit | 10,000 | long_key | 150.90 | 136.70 | -9.4% |
| C | set_new | 100,000 | long_key | 786.80 | 700.30 | -11.0% |
| C | set_overwrite | 100,000 | long_key | 550.90 | 558.20 | +1.3% |
| C | get_hit | 100,000 | long_key | 840.80 | 857.90 | +2.0% |
| C | get_miss | 100,000 | long_key | 345.80 | 332.90 | -3.7% |
| C | delete_hit | 100,000 | long_key | 806.90 | 815.40 | +1.1% |
| C | exists_hit | 100,000 | long_key | 511.80 | 524.00 | +2.4% |
| C | set_new | 1,000 | large_value | 440.50 | 391.80 | -11.1% |
| C | set_overwrite | 1,000 | large_value | 374.60 | 367.20 | -2.0% |
| C | get_hit | 1,000 | large_value | 271.30 | 299.40 | +10.4% |
| C | get_miss | 1,000 | large_value | 28.20 | 19.40 | -31.2% |
| C | delete_hit | 1,000 | large_value | 133.10 | 135.30 | +1.7% |
| C | exists_hit | 1,000 | large_value | 23.30 | 23.10 | -0.9% |
| C | set_new | 10,000 | large_value | 823.80 | 902.60 | +9.6% |
| C | set_overwrite | 10,000 | large_value | 707.70 | 810.80 | +14.6% |
| C | get_hit | 10,000 | large_value | 526.10 | 569.40 | +8.2% |
| C | get_miss | 10,000 | large_value | 35.50 | 37.80 | +6.5% |
| C | delete_hit | 10,000 | large_value | 342.60 | 322.70 | -5.8% |
| C | exists_hit | 10,000 | large_value | 42.10 | 39.10 | -7.1% |
| D | read_heavy | 100,000 | short | 97.30 | 100.50 | +3.3% |
| D | write_heavy | 100,000 | short | 231.50 | 191.50 | -17.3% |
| D | mixed | 100,000 | short | 163.00 | 149.60 | -8.2% |
| D | delete_heavy | 100,000 | short | 147.40 | 138.60 | -6.0% |
| D | overwrite_hot (1,000 keys) | 1,000 | short | 24.60 | 24.30 | -1.2% |
| D | get_sequential | 100,000 | short | 51.60 | 38.90 | -24.6% |
| D | get_random | 100,000 | short | 84.30 | 70.60 | -16.3% |
| E | parser_set | 100,000 | short | 131.60 | 120.70 | -8.3% |
| E | parser_get | 100,000 | short | 112.30 | 113.70 | +1.2% |
| E | parser_set | 10,000 | large_value | 715.80 | 696.10 | -2.8% |
| E | processor_set | 100,000 | short | 154.20 | 153.90 | -0.2% |
| E | processor_get | 100,000 | short | 78.30 | 79.10 | +1.0% |
| E | processor_get | 10,000 | large_value | 596.40 | 546.00 | -8.5% |
| E | stack_set_get (parse+execute) | 200,000 | short | 233.00 | 213.10 | -8.5% |
| E | cli_in_memory (streams) | 200,000 | short | 384.70 | 344.20 | -10.5% |
| F | mirror_insert (no reserve) | 1,000,000 | short | 553.80 | 515.70 | -6.9% |
| F | mirror_insert (reserve(N) first) | 1,000,000 | short | 353.70 | 332.60 | -6.0% |
| G | executable_piped (wall s) | 200,001 | short | 1.04 | 1.02 | -2.1% |
| rows 115, mean |diff| 8.3%, median |diff| 6.5%, P90 |diff| 19.3%, max |diff| 40.2% | max | |diff| | 40.2% |

Summary over 115 rows: median |difference| 6.5%, mean 8.3%, 90th percentile 19.3%, maximum 40.2%. 48 rows under 5%, 29 rows 5–10%, 26 rows 10–20%, 13 rows 20% or more.
