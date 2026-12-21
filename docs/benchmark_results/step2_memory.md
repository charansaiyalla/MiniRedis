# Step 2 memory re-measurement

Raw output of `miniredis_bench --only memory` after Step 2 changed the stored type from `std::string` to `Entry { std::string value; std::uint64_t version; }`. Release build (`-O3`), GCC 16.2, Windows 11, Intel i5-13500H, one run, recorded on 2026-12-21. Only the memory section was re-run; all other figures in [baseline.md](baseline.md) and [comparison.md](comparison.md) are from Phase 14 and were not repeated.

The Phase 14 figures for comparison are in [performance_analysis.md](../performance_analysis.md#3-memory-usage-per-entry).

## F. Memory and hash-table behaviour

Private bytes = Windows `PrivateUsage` of this process (includes the benchmark's own datasets and allocator caching). Requested bytes = bytes passed to `operator new` (excludes allocator headers and alignment).

| Profile | Entries | Stage | Private bytes | Δ vs empty store | Requested bytes per entry (insert) | Allocs per entry (insert) |
|---|---:|---|---:|---:|---:|---:|
| short | 100,000 | empty store | 13.9 MiB | 0 B |  |  |
| short | 100,000 | after inserting all | 25.5 MiB | 11.6 MiB | 115.3 B | 1.00 |
| short | 100,000 | after deleting half | 25.5 MiB | 11.6 MiB |  |  |
| short | 100,000 | after deleting all | 15.4 MiB | 1.4 MiB |  |  |
| short | 100,000 | after re-inserting all | 25.3 MiB | 11.4 MiB |  |  |
| short | 100,000 | after clear() | 15.3 MiB | 1.4 MiB |  |  |
| short | 100,000 | after destroying store | 14.0 MiB | 100.0 KiB |  |  |
| short | 1,000,000 | empty store | 131.7 MiB | 0 B |  |  |
| short | 1,000,000 | after inserting all | 237.7 MiB | 105.9 MiB | 110.8 B | 1.00 |
| short | 1,000,000 | after deleting half | 237.7 MiB | 105.9 MiB |  |  |
| short | 1,000,000 | after deleting all | 143.1 MiB | 11.4 MiB |  |  |
| short | 1,000,000 | after re-inserting all | 238.3 MiB | 106.6 MiB |  |  |
| short | 1,000,000 | after clear() | 142.9 MiB | 11.2 MiB |  |  |
| short | 1,000,000 | after destroying store | 131.8 MiB | 104.0 KiB |  |  |
| medium | 100,000 | empty store | 53.8 MiB | 0 B |  |  |
| medium | 100,000 | after inserting all | 83.6 MiB | 29.8 MiB | 277.3 B | 3.00 |
| medium | 100,000 | after deleting half | 83.6 MiB | 29.8 MiB |  |  |
| medium | 100,000 | after deleting all | 55.8 MiB | 2.0 MiB |  |  |
| medium | 100,000 | after re-inserting all | 82.7 MiB | 28.9 MiB |  |  |
| medium | 100,000 | after clear() | 55.9 MiB | 2.0 MiB |  |  |
| medium | 100,000 | after destroying store | 54.5 MiB | 732.0 KiB |  |  |
| medium | 1,000,000 | empty store | 511.2 MiB | 0 B |  |  |
| medium | 1,000,000 | after inserting all | 806.5 MiB | 295.3 MiB | 272.8 B | 3.00 |
| medium | 1,000,000 | after deleting half | 806.5 MiB | 295.3 MiB |  |  |
| medium | 1,000,000 | after deleting all | 528.4 MiB | 17.2 MiB |  |  |
| medium | 1,000,000 | after re-inserting all | 806.5 MiB | 295.3 MiB |  |  |
| medium | 1,000,000 | after clear() | 538.6 MiB | 27.4 MiB |  |  |
| medium | 1,000,000 | after destroying store | 527.5 MiB | 16.3 MiB |  |  |

### Hash-table growth (mirror `std::unordered_map<std::string, Entry>`, Entry = value + 64-bit version, 1,000,000 `short` entries)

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

### Rehash cost: inserting 1,000,000 entries into the mirror map with and without `reserve()`

| Benchmark | Entries | Profile | Throughput (median, min–max) | ns/op (median) | P50 | P95 | P99 | Max | Allocs/op | Bytes/op | Status |
|---|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| mirror_insert (no reserve) | 1,000,000 | short | 1.59 M/s (1.56 M–1.61 M) | 628.3 | 467.6 | 846.1 | 1173.8 | 409725.4 | 1.00 | 110.8 | ok |
| mirror_insert (reserve(N) first) | 1,000,000 | short | 2.25 M/s (2.21 M–2.35 M) | 444.6 | 418.0 | 750.4 | 1061.3 | 3779.3 | 1.00 | 88.0 | ok |
