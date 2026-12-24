# Cluster benchmark results

Measured with `miniredis_cluster_bench` (`benchmarks/ClusterBenchmark.cpp`) on 2026-12-22. Summary and context: [performance.md](../performance.md#cluster); design: [cluster.md](../cluster.md), [replication.md](../replication.md), [sharding.md](../sharding.md).

## Environment

| | |
|---|---|
| Machine | Laptop, Intel Core i5-13500H (4 performance + 8 efficiency cores, 16 hardware threads), 13.7 GB RAM visible to Windows |
| System | Windows 11 Home (build 26300) |
| Compiler | GCC 16.2 (MSYS2 MinGW-w64), Release build (`-O3`), libsodium 1.0.22 |
| Network | Loopback only. Every node is a separate `MiniRedisTcpServer` process; clients are threads of the benchmark process. Clients and all nodes share the same 16 hardware threads |
| Nodes | Persistence off (its cost is in [persistence.md](persistence.md)), 4 command workers per node, log level `warning`, heartbeat 200 ms |
| Background | The development GUI (an idle `MiniRedisServer` and the Vite dev server) was running; nothing else was started during the runs |

## Method

- **Three complete runs**, one after the other. Tables show the **median** of the three, and for the main figure the range (lowest–highest) in brackets. The third run was slower across the board (for example single-node SET 15.4k ops/s against 21.6k and 22.6k), which is typical of this laptop's power and thermal management; that is why ranges are wide, and why medians are reported. Differences smaller than the ranges are not claimed.
- **Client workloads.** Each row starts its clients fresh. "1 client" runs 20,000 operations; "8 clients" runs 8 × 5,000, each client on its own connection; 16 KiB SETs run 4,000 operations. Latency is measured per request on the client (RESP round trip, including forwarding), and percentiles are over all requests. `ops/s` is requests divided by wall time. No warm-up round: every row runs on fresh connections and starts from the previous row's data. Pipelined rows send 200 batches of 100 SETs; per-request latency is not meaningful there (—).
- **Topologies.** *Single node*: clustering off (the baseline). *1-node cluster*: clustering on, all 16384 slots local, so the cost of routing and the replication log without any forwarding. *3 shards*: three primaries after `CLUSTER SETUP`, so about two thirds of the keys are forwarded; "clients on one node" connects every client to the same node, "clients spread" spreads them over the three. *Primary + replica*: one replica streaming from the primary, with `min_replicas` 0 (asynchronous) and 1 (each write waits for the replica's acknowledgement); clients connect to the primary.
- **Replication lag.** 8 clients write 25,000 SETs each to the primary while a sampler reads the primary's and then the replica's offset (`CLUSTER REPLICATION`) every 10 ms; max lag is the largest difference seen (the two reads are not simultaneous, so it slightly overstates the lag). After the last write, the benchmark reads both offsets again (lag at end) and measures how long the replica takes to reach the primary's offset (catch-up; 0.1 ms means it had already caught up at the first check).
- **Initial synchronisation.** A new replica joins a primary that already holds the data set; the time is from its start until it reports `synced:1`, and the key count on the replica is checked afterwards.
- **Migration.** Two primaries share the slots after `SETUP`; the benchmark fills the data set through the cluster, then migrates the first node's whole slot range to the second and waits for `phase=done`. "Keys left on source" is checked afterwards (0 means every key moved and was cleaned up). The slot range differs between runs because node ids are random.
- **Not measured:** real networks, persistence together with replication, more than one replica, clusters larger than three nodes, long runs.

Raw output of each run is not kept in the repository; the medians and ranges below are computed from the three outputs.

## Client workloads

| Topology | Workload | ops/s | p50 µs | p99 µs | errors |
|---|---|---:|---:|---:|---:|
| single node, cluster off | SET 64 B, 1 client | 21640 (15406–22589) | 41.1 | 109.7 | 0 |
| single node, cluster off | GET, 1 client | 22419 (15381–22481) | 41.5 | 107.4 | 0 |
| single node, cluster off | SET 64 B, 8 clients | 55757 (39359–56607) | 125.6 | 340.9 | 0 |
| single node, cluster off | GET, 8 clients | 53422 (37663–54677) | 131.8 | 342.6 | 0 |
| single node, cluster off | 80% GET / 20% SET, 8 clients | 39197 (38956–57979) | 151.8 | 456.6 | 0 |
| single node, cluster off | DELETE, 8 clients | 47839 (40698–55678) | 139.4 | 366.9 | 0 |
| single node, cluster off | SET 16 KiB, 1 client | 16014 (13009–17143) | 55.9 | 136.5 | 0 |
| single node, cluster off | SET pipelined x100, 1 client | 645528 (502651–674473) | — | — | 0 |
| 1-node cluster (all slots local) | SET 64 B, 1 client | 20345 (16154–20810) | 46.4 | 94.3 | 0 |
| 1-node cluster (all slots local) | GET, 1 client | 20189 (16161–21831) | 46.2 | 108.9 | 0 |
| 1-node cluster (all slots local) | SET 64 B, 8 clients | 46196 (39690–50993) | 146.4 | 389.4 | 0 |
| 1-node cluster (all slots local) | GET, 8 clients | 42897 (39896–52250) | 150.7 | 471.6 | 0 |
| 1-node cluster (all slots local) | 80% GET / 20% SET, 8 clients | 44944 (39019–53644) | 146.2 | 408.7 | 0 |
| 1-node cluster (all slots local) | DELETE, 8 clients | 41969 (38934–45351) | 146.9 | 459.3 | 0 |
| 1-node cluster (all slots local) | SET 16 KiB, 1 client | 11888 (10925–13444) | 76.1 | 168.9 | 0 |
| 1-node cluster (all slots local) | SET pipelined x100, 1 client | 377474 (322208–405628) | — | — | 0 |
| 3 shards, clients on one node | SET 64 B, 1 client | 10583 (7908–11686) | 101.6 | 224.3 | 0 |
| 3 shards, clients on one node | GET, 1 client | 11121 (8790–12355) | 101.2 | 181.6 | 0 |
| 3 shards, clients on one node | SET 64 B, 8 clients | 20097 (18738–24191) | 382.7 | 705.4 | 0 |
| 3 shards, clients on one node | GET, 8 clients | 21508 (18256–23822) | 358.1 | 647.4 | 0 |
| 3 shards, clients on one node | 80% GET / 20% SET, 8 clients | 20748 (18198–22863) | 368.9 | 657.2 | 0 |
| 3 shards, clients on one node | DELETE, 8 clients | 21315 (13718–22770) | 360.8 | 662.4 | 0 |
| 3 shards, clients on one node | SET 16 KiB, 1 client | 7135 (2026–8009) | 143.6 | 352.2 | 0 |
| 3 shards, clients on one node | SET pipelined x100, 1 client | 23724 (6769–26221) | — | — | 0 |
| 3 shards, clients spread | SET 64 B, 1 client | 10428 (5356–11117) | 108.2 | 197.0 | 0 |
| 3 shards, clients spread | GET, 1 client | 10602 (4306–11358) | 106.6 | 197.0 | 0 |
| 3 shards, clients spread | SET 64 B, 8 clients | 27108 (15787–30823) | 292.1 | 508.1 | 0 |
| 3 shards, clients spread | GET, 8 clients | 27094 (16016–29991) | 299.6 | 513.7 | 0 |
| 3 shards, clients spread | 80% GET / 20% SET, 8 clients | 26611 (16264–26626) | 304.3 | 521.3 | 0 |
| 3 shards, clients spread | DELETE, 8 clients | 26420 (16082–28046) | 311.3 | 523.4 | 0 |
| 3 shards, clients spread | SET 16 KiB, 1 client | 7303 (1114–7872) | 145.4 | 304.9 | 0 |
| 3 shards, clients spread | SET pipelined x100, 1 client | 22321 (3662–22721) | — | — | 0 |
| primary + 1 replica, min_replicas 0 | SET 64 B, 1 client | 8100 (3247–11999) | 122.4 | 225.5 | 0 |
| primary + 1 replica, min_replicas 0 | GET, 1 client | 14619 (3453–18339) | 57.3 | 180.8 | 0 |
| primary + 1 replica, min_replicas 0 | SET 64 B, 8 clients | 28381 (13166–31966) | 208.3 | 657.8 | 0 |
| primary + 1 replica, min_replicas 0 | GET, 8 clients | 39510 (13955–43794) | 168.5 | 468.9 | 0 |
| primary + 1 replica, min_replicas 0 | 80% GET / 20% SET, 8 clients | 31935 (14386–33627) | 188.1 | 568.4 | 0 |
| primary + 1 replica, min_replicas 0 | DELETE, 8 clients | 29138 (14087–32497) | 201.4 | 658.0 | 0 |
| primary + 1 replica, min_replicas 0 | SET 16 KiB, 1 client | 9700 (2395–10345) | 92.3 | 181.4 | 0 |
| primary + 1 replica, min_replicas 0 | SET pipelined x100, 1 client | 355596 (95875–357181) | — | — | 0 |
| primary + 1 replica, min_replicas 1 | SET 64 B, 1 client | 6965 (2740–7739) | 128.5 | 373.0 | 0 |
| primary + 1 replica, min_replicas 1 | GET, 1 client | 17956 (10505–18293) | 52.6 | 113.8 | 0 |
| primary + 1 replica, min_replicas 1 | SET 64 B, 8 clients | 16145 (8618–16351) | 478.8 | 731.4 | 0 |
| primary + 1 replica, min_replicas 1 | GET, 8 clients | 41617 (16607–46301) | 167.8 | 453.0 | 0 |
| primary + 1 replica, min_replicas 1 | 80% GET / 20% SET, 8 clients | 30323 (15983–31453) | 191.2 | 622.0 | 0 |
| primary + 1 replica, min_replicas 1 | DELETE, 8 clients | 14919 (8087–18462) | 501.5 | 952.7 | 0 |
| primary + 1 replica, min_replicas 1 | SET 16 KiB, 1 client | 4989 (2763–5254) | 182.7 | 404.0 | 0 |
| primary + 1 replica, min_replicas 1 | SET pipelined x100, 1 client | 9938 (6554–10920) | — | — | 0 |

## Replication throughput and lag

| Load | Write ops/s | Max lag (records) | Lag at end (records) | Catch-up ms | Replicated records/s |
|---|---:|---:|---:|---:|---:|
| 200000 SETs (64 B) by 8 clients | 30058 (18423–31762) | 329 | 0 | 0.1 | 29998 |

## Initial synchronisation (full sync of a new replica)

| Data set | Seconds to synced | MiB/s | Keys on the replica |
|---|---:|---:|---:|
| 100000 keys x 256 B (24.4 MiB of values) | 1.35 (1.35–1.76) | 18.0 | 100000 |
| 20000 keys x 16384 B (312.5 MiB of values) | 14.54 (13.93–28.08) | 21.5 | 20000 |

## Slot migration

Each run moved one node's whole range to the other (about 50,000 keys of 256 B, or about 10,000 keys of 16 KiB). The three runs:

| Data | Run 1 | Run 2 | Run 3 |
|---|---|---|---|
| ~50,000 keys × 256 B | 49,400 keys in 0.29 s (172k keys/s, 42 MiB/s) | 51,600 keys in 0.31 s (166k keys/s, 40 MiB/s) | 49,000 keys in 0.61 s (81k keys/s, 20 MiB/s) |
| ~10,000 keys × 16 KiB | 10,700 keys in 1.85 s (5.8k keys/s, 90 MiB/s) | 9,600 keys in 1.81 s (5.3k keys/s, 83 MiB/s) | 9,700 keys in 3.87 s (2.5k keys/s, 39 MiB/s) |

Every run ended with 0 keys on the source and all keys on the target. Writes to the moving slots wait (`TRYAGAIN`) for these durations.

## Replication overhead, alternating runs

Measured with `miniredis_cluster_bench --replication-overhead 2`: each round runs the same four workloads on a 1-node cluster and then on a primary with one replica (`min_replicas 0`), so both topologies see the same machine conditions, and the ratio of the two is taken per round. Two rounds per run; the server binaries being compared were run alternately (before, after, before, after, …) with the same benchmark binary. Ratios are replica / 1-node cluster (1.00 = no overhead): median, with the lowest and highest round in brackets.

| Server build | Rounds | SET 64 B, 1 client | SET 64 B, 8 clients | GET, 1 client | SET pipelined x100 |
|---|---:|---:|---:|---:|---:|
| Before (wake-up under the log lock, every append) | 8 | 0.72 (0.57–0.90) | 0.79 (0.64–0.91) | 0.93 (0.63–1.15) | 0.79 (0.52–1.27) |
| After: wake-up after unlocking, only when a FETCH is waiting (kept) | 8 | 0.78 (0.56–0.92) | 0.84 (0.70–1.00) | 1.00 (0.80–1.31) | 0.81 (0.58–1.41) |

Earlier comparisons under the same method (six rounds each, a separate session):

| Server build | SET 1 client | SET 8 clients | GET 1 client | SET pipelined |
|---|---:|---:|---:|---:|
| Before | 0.81 (0.61–1.58) | 0.80 (0.66–1.11) | 0.95 (0.78–1.06) | 0.73 (0.65–1.03) |
| Wake-up after unlocking only | 0.74 (0.43–0.89) | 0.82 (0.71–1.02) | 0.98 (0.55–1.91) | 0.78 (0.66–1.16) |
| Batching window: FETCH held up to 200 µs (or 64 records) for more records (rejected) | 0.80 (0.61–0.94) | 0.89 (0.65–1.06) | 0.76 (0.52–2.64) | 0.60 (0.39–1.33) |

Replication lag under 8 writing clients (200,000 SETs, same runs) did not change: the largest lag seen was 8–416 records in every variant, and the replica had caught up by the first check after the last write in every run.

What this shows, and what it does not:

- **No change gave a gain larger than the run-to-run spread.** The kept change moves the medians by about 5 points in the right direction, but GETs, which it cannot affect, moved by as much. It is kept because it does strictly less work (no wake-up system call while the replica's FETCH is busy sending, and the woken thread does not immediately block on the lock it was woken under) and changes no ordering: records are still appended and sent in offset order, under the same lock.
- **The batching window was rejected.** Pipelined writes got slower (0.60) and nothing else improved beyond the spread. On Windows a sub-millisecond timed wait is rounded up to the scheduler tick, and every append during the window still woke the waiting thread. It would also have delayed acknowledgements, so it was never enabled for `min_replicas` ≥ 1.
- **Fetching is already notification-driven**: a FETCH waits on the log's condition variable and returns as soon as a record is appended (long poll), and the next FETCH doubles as the acknowledgement. Nothing polls on a timer.
- **The remaining overhead was not isolated.** No profiler is available in this toolchain, and the replica process competes with the clients and the primary for the same 16 hardware threads (4 performance cores). Whether it remains on separate machines was not measured.
- **Durability and consistency are unchanged**: `min_replicas` still waits for the replica's acknowledgement of each write's offset, and nothing is acknowledged earlier than before.

## Write lease overhead, alternating runs

Measured on 2026-12-24 with `miniredis_cluster_bench --coordination-overhead 6` (same machine, on mains power; Docker and the development servers stopped). Each round runs the same four workloads on a 1-node cluster without voters and then on a 1-node cluster that is its own single voter, so every write passes the write-lease commit point ([replication.md](../replication.md#write-leases)): the engine checks the lease under its lock before changing anything. Ratios are voter / no voters per round (1.00 = no overhead): median, with the lowest and highest round in brackets.

| Rounds | SET 64 B, 1 client | SET 64 B, 8 clients | GET, 1 client | SET pipelined x100 | errors |
|---:|---:|---:|---:|---:|---:|
| 6 | 0.99 (0.94–1.06) | 1.00 (0.92–1.03) | 1.00 (0.96–1.10) | 0.96 (0.87–1.05) | 0 |

Absolute throughput in these rounds: SET 1 client 16.8k–21.9k ops/s, SET 8 clients 42k–62k, GET 1 client 15.5k–23.0k, pipelined 368k–497k (rounds 4–6 were slower for both topologies alike, which is why only per-round ratios are compared). An earlier 4-round run of the same comparison, made by mistake while the laptop ran on battery (CPU at 1.5 of 2.6 GHz, every figure about a quarter of these), gave 1.04, 0.98, 1.00 and 0.97.

**What this shows:** for request/response traffic the lease check costs nothing measurable. For pipelined writes, where the server's work per command dominates, a cost of a few percent (median 0.96–0.97 in both runs) is possible but within the spread. Not measured: a node with remote voters (the lease is renewed in the background and is not on the write path, so only the local check is), and other machines.

## Regression check of the final changes

- **Cluster benchmark, first rows** (one run on 2026-12-24, on mains power, after every change of the final round): single node SET 1 client 21,266 ops/s, GET 23,584, SET 8 clients 64,453, pipelined 644,538; 1-node cluster SET 1 client 21,498, GET 21,951, SET 8 clients 59,820, pipelined 389,035; 3 shards with clients on one node SET 1 client 11,875, SET 8 clients 33,831. Every figure is within or above the ranges of the three runs above, so the write commit point and the other fixes show no regression there. This is one run, not three, and it was stopped after these rows.
- **Single-node TCP and RESP path** (`miniredis_resp_bench`, in-process server): the last committed version and the final version, built the same way, run alternately in six pairs (ABBA order). Median per-pair ratios (final / committed): line protocol 1.02, 1.05 and 1.05 with 1, 4 and 16 clients; RESP 1.04, 1.02 and 1.00; batches of 16 and 128 commands 0.97 and 1.02. No regression beyond the spread. One pair, run while the machine was still coming out of battery mode, favoured the final version by about 2×; it does not change the medians.

## Analysis

- **Cluster mode with all slots local costs little per request, but shows in server CPU per command.** Single-client latency is within the noise (SET 20.3k vs 21.6k ops/s). With 8 clients it is 46k vs 56k ops/s, and pipelined SETs, where the server's work per command dominates, reach 377k vs 646k ops/s. Each command is now also routed (slot hash, map lookup under the node's lock, a shared lock on the write barrier), and each write is encoded and checksummed into the replication log, even with no replica.
- **Large values: the CRC-32 was the main extra cost, and was optimised.** A first run had 16 KiB SETs in a 1-node cluster at 10,290 ops/s against 17,153 without clustering. The replication log checksums every record; the old bytewise CRC-32 ran at about 340–540 MiB/s, which is about 41 µs per 16 KiB value. It was replaced by a table-sliced CRC-32 (`src/persistence/FileIo.cpp`, used by the AOF, snapshots and the replication log), measured in a separate microbenchmark at **4.3–5.9× the throughput** (about 1.7–2.8 GiB/s; three rounds at 64 B, 4 KiB, 16 KiB and 1 MiB). A test checks it against the published CRC-32 vectors (empty input, "a", "abc", "123456789", the pangram, 32 zero and 32 0xFF bytes), binary input with NUL bytes, a 1 MiB + 3 byte input in one call and in uneven pieces (expected values from zlib), and a bytewise reference for every length, alignment and split. The function's output is unchanged for every input, so AOF files, snapshots and replication records written by earlier builds still verify. The medians above are after the change (11,888 ops/s, range 10,925–13,444). The end-to-end gain is smaller than the range, so it is not claimed as a number; the CRC cost itself is now about 8.6 µs per 16 KiB.
- **Forwarding roughly halves single-client throughput and does not scale out on one machine.** With 3 shards, about two thirds of the requests take an extra round trip over the cluster bus: p50 latency goes from 41 to about 100 µs. Spreading clients over the nodes helps (27k vs 20k ops/s with 8 clients) but stays below one node, because on one laptop the three nodes and the clients compete for the same cores and every forwarded request costs work on two nodes. A real deployment, where each node has its own machine, would behave differently; that was not measured.
- **Pipelines lose their benefit when forwarded.** A pipelined batch is forwarded command by command, each waiting for its answer (to keep replies in order and never retry a command with an unknown outcome): 23k vs 646k ops/s. This is the largest measured gap and the clearest candidate for future work (forwarding a batch per owner).
- **Asynchronous replication costs about a quarter of single-client write throughput, not two thirds.** The table above compares runs made minutes apart (8.1k against 21.6k single-node SETs), and this laptop's speed drifts by more than that between runs. Measured instead with both topologies alternating under the same conditions ([below](#replication-overhead-alternating-runs)), a primary with one replica reaches about 0.72–0.78 of a 1-node cluster's single-client SET throughput and 0.79–0.84 with 8 clients, while GETs stay at 0.93–1.00. The cost is specific to writes: each write wakes the replica's waiting FETCH, so it costs a bus reply, a new FETCH and several thread wake-ups in two processes that share the cores with the clients. Three changes were tried; see the next section.
- **`min_replicas 1` costs one replica round trip per write.** Single-client SETs: 7.0k ops/s; with 8 clients, 16k ops/s and p50 479 µs, because each write waits for the replica's next fetch. Reads are unaffected (GET with 8 clients 41.6k ops/s).
- **The replica keeps up.** Under about 30k writes/s the largest lag seen was a few hundred records (about 10 ms of writes at that rate), and the replica had caught up by the first check after the last write.
- **Initial synchronisation runs at about 18–22 MiB/s** in two of three runs (11 MiB/s in the slow run): 24 MiB in 1.4 s, 312 MiB in 14.5 s. It includes building the snapshot on the primary, sending it in 4 MiB chunks, writing it to a temporary file on the replica, verifying it and loading it; the stages were not timed separately. This is slow compared with loopback bandwidth and is a candidate for optimisation; it does not block the primary's clients.
- **Migration moves 5–10 k large keys/s or about 80–170 k small keys/s.** The copy is batched; the remaining time per key is reading, encoding and applying it on both sides.
