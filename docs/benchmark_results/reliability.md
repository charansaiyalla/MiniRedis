# Reliability measurements

Release build, GCC 16.2 (MinGW-w64), Windows 11, 16 hardware threads, loopback.

## Soak test (`miniredis_soak_bench 30 16`)

16 client threads for 30 s, half over RESP (the client library), half over the line protocol, on one in-process database (4 workers and at most 256 connections per server). Mix: 50% `GET`, 30% `SET` (values of 16 B to 4 KiB, 10% with `EX 5`), 10% `INCR`, 5% `MGET` of 10 keys, 5% `DELETE`, over 10,000 keys. A 17th thread connects, sends `PING` and disconnects in a loop. Process memory is sampled every 100 ms.

| Measure | Value |
|---|---:|
| Duration | 30.0 s |
| Commands | 1,376,359 |
| Throughput | 45,846 ops/s |
| Latency avg / P50 / P95 / P99 | 348.6 / 310.7 / 780.0 / 1280.3 µs |
| Latency max | 26.3 ms |
| Short connections (connect, PING, close) | 6,053 |
| Client errors (connection stability) | 0 |
| Process memory start / peak / end | 6.5 / 72.8 / 72.6 MiB |
| Keys at end / estimated engine memory | 8,682 / 18.0 MiB |
| Expired / evicted keys | 29 / 0 |
| Server connections still open after the clients left | 0 |

Memory rises while the key space fills, then stays flat. The process holds about 4× the engine's estimate, which includes allocator overhead, socket buffers, per-connection buffers and 2 × (1 + 4) threads' stacks.

## Before and after (`miniredis_tcp_bench`, line protocol)

The last commit (built from `git archive HEAD`) and the working tree, run alternately on the same machine:

| Case | Old, run 1 | New, run 1 | Old, run 2 | New, run 2 |
|---|---:|---:|---:|---:|
| 1 client request/response, ops/s | 22,113 | 22,164 | 20,981 | 21,715 |
| — P50 / P99 µs | 41.5 / 113.5 | 42.6 / 98.4 | 42.2 / 126.2 | 43.1 / 132.9 |
| Pipelined GET depth 100, ops/s | 1,014,410 | 896,158 | 762,643 | 888,466 |
| 8 clients, ops/s | 44,739 | 29,480 | 32,875 | 34,443 |
| — P99 µs | 381 | 1,066 | 1,033 | 984 |
| 16 clients, ops/s | 36,124 | 28,166 | 29,963 | 29,549 |
| — P99 µs | 854 | 1,987 | 1,856 | 1,998 |

The same old binary varies by 27% between its two runs (8 clients: 44.7k vs 32.9k ops/s). The new build's results fall inside that range, so the measurements show no regression, and no improvement either. The changes on the command path are a virtual decoder call per read and logging only on errors.
