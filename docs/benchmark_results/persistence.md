# Persistence measurements

Release build, GCC 16.2 (MinGW-w64), Windows 11, 16 hardware threads, NVMe
SSD, data directory in the user's temporary folder. Every number depends
heavily on the disk. `always` mostly measures the device's flush latency.

## Engine level (`miniredis_persistence_bench 200000`)

`SET` commands go through `CommandProcessor` with the `PersistenceManager`
as its write gate, as in the servers, but with no network. Each thread
writes over 10,000 keys of its own. `off` means no persistence. There were
two runs.

| Policy | Threads | Run 1 ops/s | Run 2 ops/s | Avg µs (run 1 / 2) | P99 µs (run 1 / 2) |
|---|---:|---:|---:|---:|---:|
| off | 1 | 1,926,273 | 1,901,643 | 0.24 / 0.24 | 0.5 / 0.6 |
| no | 1 | 362,113 | 456,760 | 2.40 / 1.91 | 19.2 / 13.9 |
| everysec | 1 | 443,578 | 330,330 | 1.85 / 2.67 | 18.9 / 20.8 |
| always | 1 | 3,242 | 3,530 | 307 / 282 | 842 / 723 |
| off | 8 | 840,858 | 816,368 | 9.0 / 9.3 | 128 / 135 |
| no | 8 | 252,449 | 284,477 | 30.6 / 27.3 | 344 / 320 |
| everysec | 8 | 224,003 | 246,852 | 34.7 / 31.4 | 374 / 346 |
| always | 8 | 9,603 | 10,247 | 831 / 779 | 1,296 / 1,199 |

What the table shows:

- **Recording a write costs about 2 µs** (`off` against `no` or
  `everysec`). That covers encoding the record, computing its checksum, and
  the buffer hand-off under the engine lock. `no` and `everysec` differ only
  by noise. The once-a-second `fsync` runs on the writer thread, not in the
  request path.
- **`always` runs at disk-flush speed.** One thread waits about 300 µs per
  write. Eight threads get about 3× the throughput, because each `fsync`
  covers every write that arrived during the previous one (group commit).

| Data set | Measure | Run 1 | Run 2 |
|---|---|---:|---:|
| 200,000 keys, 64-byte values | Snapshot (copy, write, `fsync`, rename, compaction) | 167 ms, 18.6 MiB | 164 ms |
| 200,000 keys, 64-byte values | Recovery: snapshot plus 20,000 AOF records | 184 ms | 181 ms |
| 200,000 keys, 64-byte values | Recovery from the AOF alone (22.8 MiB, 200,000 records) | 224 ms | 237 ms |

## Over the network (`MiniRedisTcpServer`, RESP)

The real server, one process per policy. A Node.js client sends RESP `SET`s
one at a time per connection and times each reply (no pipelining). There
were 20,000 requests per client; for `always`, 2,000.

| Policy | 1 client ops/s | 1 client avg / P99 µs | 8 clients ops/s | 8 clients avg / P99 µs |
|---|---:|---:|---:|---:|
| off | 15,160 | 63.5 / 184.5 | 33,919 | 228 / 505 |
| no | 14,409 | 68.6 / 202.0 | 28,544 | 272 / 501 |
| everysec | 16,134 | 61.3 / 171.1 | 28,394 | 274 / 521 |
| always | 2,156 | 460 / 1,184 | 10,015 | 789 / 1,458 |

What the table shows:

- **One client:** `everysec` and `no` are within the run-to-run noise of
  `off`. A network round trip costs about 60 µs; the persistence cost is
  about 2 µs.
- **Eight clients:** throughput is about 16% lower with the AOF.
  - Every write now does more work while holding the engine lock, so
    concurrent writers wait for each other longer.
  - The writer thread competes for CPU time.
- **`always`** gives up 85% of single-client throughput in exchange for
  losing no acknowledged write even on a power cut.

This is not "negligible" in general. It is small for `everysec` and `no` at
these request rates, and large for `always`.

## Reproducing

```powershell
cmake --build build-release
.\build-release\benchmarks\miniredis_persistence_bench.exe 200000
```

The network numbers came from starting `MiniRedisTcpServer.exe` with
`MINIREDIS_PERSISTENCE` and `MINIREDIS_AOF_FSYNC` set, then running a
RESP `SET` loop against its RESP port. The loop is a 50-line Node.js script
that is not part of the repository.
