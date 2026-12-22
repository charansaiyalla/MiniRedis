# RESP protocol benchmark

`miniredis_resp_bench` (benchmarks/RespBenchmark.cpp), Release build, GCC 16.2 (MinGW-w64), Windows 11, 16 hardware threads. The server runs in-process; clients are threads on the loopback interface. Two consecutive runs are shown where they differ noticeably, to give an idea of the noise.

## Codec (single thread, no network)

Requests are encoded into one buffer, then decoded in 16 KiB pieces, as a socket would deliver them.

| Case | items/s (run 1) | MiB/s (run 1) | items/s (run 2) | MiB/s (run 2) |
|---|---:|---:|---:|---:|
| encode SET, 16 B value | 4,965,404 | 231.5 | 5,947,655 | 277.3 |
| decode SET, 16 B value | 6,792,924 | 316.7 | 6,582,303 | 306.9 |
| encode bulk reply, 16 B | 14,241,261 | 312.4 | 16,696,163 | 366.2 |
| decode bulk reply, 16 B | 10,342,866 | 226.9 | 13,208,469 | 289.7 |
| encode SET, 1024 B value | 1,608,234 | 1624.1 | 1,737,337 | 1754.4 |
| decode SET, 1024 B value | 3,529,491 | 3564.2 | 3,978,089 | 4017.2 |
| encode bulk reply, 1024 B | 1,940,711 | 1911.9 | 1,805,957 | 1779.1 |
| decode bulk reply, 1024 B | 6,293,227 | 6199.7 | 5,740,248 | 5655.0 |
| encode SET, 64 KiB value | 24,874 | 1555.5 | 22,942 | 1434.7 |
| decode SET, 64 KiB value | 42,285 | 2644.3 | 49,844 | 3116.9 |
| encode bulk reply, 64 KiB | 34,854 | 2178.7 | 32,129 | 2008.4 |
| decode bulk reply, 64 KiB | 82,084 | 5131.0 | 41,249 | 2578.4 |

The codec is not a bottleneck: decoding a small request costs about 0.15 µs, against about 45 µs for a loopback round trip.

## Request/response (alternating SET and GET, 4 workers per server, 2 s per case)

| Case | clients | ops/s | avg µs | P50 µs | P95 µs | P99 µs |
|---|---:|---:|---:|---:|---:|---:|
| line protocol | 1 | 23,159 | 43.1 | 42.2 | 45.7 | 105.0 |
| RESP (client library) | 1 | 20,056 | 49.8 | 47.0 | 69.3 | 131.0 |
| line protocol | 4 | 42,997 | 92.9 | 73.8 | 147.5 | 199.3 |
| RESP (client library) | 4 | 37,717 | 105.9 | 95.1 | 158.3 | 209.8 |
| line protocol | 16 | 53,787 | 297.2 | 250.9 | 556.6 | 660.2 |
| RESP (client library) | 16 | 42,050 | 380.3 | 376.8 | 621.0 | 713.4 |

Second run: line 22,525 / 36,783 / 54,420 ops/s; RESP 20,540 / 37,495 / 46,449 ops/s.

RESP is 5–20% slower per request in these runs. The server side does the same work for both protocols. The difference is mostly in the client: `Client` uses non-blocking sockets and `poll()` to enforce its operation timeout, while the line `TcpClient` uses blocking calls with `SO_RCVTIMEO`.

## Pipelining (one client, `executeBatch` of GETs)

| Depth | batches/s | commands/s | avg µs | P99 µs |
|---:|---:|---:|---:|---:|
| 16 | 17,776 | 284,000 | 56.2 | 128.7 |
| 128 | 7,957 | 1,018,000 | 125.6 | 305.9 |

## Value size (one client, GET of a stored value)

| Case | ops/s | avg µs | P50 µs | P99 µs |
|---|---:|---:|---:|---:|
| line GET 16 B | 22,467 | 44.4 | 42.9 | 119.9 |
| RESP GET 16 B | 19,475 | 51.3 | 46.9 | 132.4 |
| line GET 4 KiB | 22,277 | 44.8 | 44.0 | 102.4 |
| RESP GET 4 KiB | 20,250 | 49.3 | 48.8 | 102.4 |
| line GET 256 KiB | 5,508 | 181.4 | 131.4 | 449.1 |
| RESP GET 256 KiB | 4,036 | 247.6 | 173.3 | 603.5 |

For 256 KiB values the RESP client decodes into a growing buffer and copies the value out, while the line client reads directly. A zero-copy decoder would close the gap; it is not needed for the current workloads.
