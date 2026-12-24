# Limitations and future scope

This document separates **what MiniRedis does not do today** from **work that could be done later**. Nothing in the "Future scope" section is implemented.

## Current limitations

These limitations apply to the code as it is now.

### Data and durability
- **Persistence is optional and off by default.** Without `MINIREDIS_PERSISTENCE=on`, data is lost when the program exits, crashes or is killed. With it, the limits in [persistence.md](persistence.md#10-limitations) apply:
  - a snapshot copies the data first, so it briefly needs about twice the memory (no `fork()`/copy-on-write);
  - after a disk failure, writes stay refused until a restart;
  - there is no export or import format;
  - `everysec` (the default) can lose about the last second of acknowledged writes if the machine crashes.
- **Strings only.** Keys and values are strings. There are no lists, hashes or sets. `INCR` and `DECR` treat a string as a signed 64-bit decimal integer for one operation and store the result as text; there are no other numeric operations (no `INCRBY`, no floating point).
- **TTLs have one-second resolution.** `EXPIRE` and `SET ... EX` take whole seconds (1 s to 100 years); there is no `PEXPIRE`, `EXPIREAT` or millisecond TTL, although the engine stores deadlines with full clock precision. TTLs run on a monotonic clock while the program runs. Persistence converts them to absolute wall-clock times, so a change of the system clock while the server is down moves the expiries with it.
- **Memory is limited only by an estimate.** `MINIREDIS_MAX_MEMORY` limits `estimated_memory_bytes`, a model of libstdc++'s container layout (map nodes, LRU list nodes, expiry-index nodes, long-string buffers and the bucket array). It does not include allocator overhead, fragmentation or the rest of the process, so the real process uses more. With another standard library or a debug build (`_GLIBCXX_DEBUG`) the real layout differs from the model.
- **The bucket array counts toward the limit and never shrinks.** Deleting keys or `CLEAR` keeps the hash table's buckets, so after a store has held many keys, a small limit can no longer be met; writes are then refused. Choose a limit well above the bucket array of the largest expected key count (8 bytes per bucket).
- **One eviction policy: LRU.** There is no LFU, random or volatile-only policy, and no `noeviction` mode other than not setting a limit. Eviction is exact LRU over a list, not Redis's sampled approximation.
- **MSET is all-or-nothing for the memory limit, not for allocation failures.** If the system itself runs out of memory (`std::bad_alloc`) part-way through a large MSET, the pairs already written stay.
- **The limit is fixed at start-up.** It is read from the environment when the program starts; no command changes it (the engine API `setMaxMemory` can).
- **Memory is not returned after deletion.** Freed entries stay with the process heap for reuse, and `CLEAR` keeps the hash table's bucket array. The memory footprint follows the peak size ([performance.md](performance.md#8-memory-observations)).

### Command language
- **Keys cannot contain whitespace** when typed at the prompt, because they are whitespace-delimited tokens. (`StorageEngine` itself accepts such keys.)
- **Values cannot contain line breaks**, because one line is one command. There is no quoting or escaping syntax.
- **`(nil)` is ambiguous in `GET` output.** A missing key and a key whose value is the literal text `(nil)` print the same. `EXISTS` tells them apart.
- **22 commands only** (21 data and utility commands plus `CLUSTER`). There is no listing or iteration over keys in the CLI, no pattern matching, and no transactions. `MSET` and `MGET` handle several keys in one command, but there is no `MULTI`/`EXEC` or `WATCH`.
- **`MSET` values are single tokens.** They cannot contain whitespace or be empty, because there is no quoting syntax. `SET` stores such values one key at a time.
- **A `SET` value ending in `EX <word>` is read as the TTL option** ([commands.md](commands.md#set)). Storing such a value needs an explicit `EX seconds` after it.
- **Replies are plain text, not Redis replies.** For example, `MGET` prints numbered lines, and a value that is literally `(nil)` looks like a missing key there too.
- **Entry versions are internal.** Every write updates a per-entry version number, but no command shows or uses it yet. With persistence, versions survive a restart; without it, they are lost on exit with the data.
- **`QUIT` and `EXIT` are the same in the CLI.** The CLI serves one session, so ending the session ends the program. The HTTP and TCP servers distinguish them from stopping (they stop for neither; over TCP, both close only that client's connection).

### Architecture and access
- **Only a RESP2 subset.** The TCP servers speak MiniRedis's own line protocol ([networking.md](networking.md)) and a RESP2 subset ([protocol.md](protocol.md)): requests must be arrays of bulk strings (no inline commands), there is no RESP3, and only MiniRedis' own commands exist, so most Redis tools are of limited use. The HTTP API is JSON ([api.md](api.md)).
- **One process, one database, unless clustered.** The CLI, `MiniRedisTcpServer` and `MiniRedisServer` are separate programs with separate databases. Within `MiniRedisServer`, all HTTP and TCP clients share one database. Servers can be joined into an experimental cluster (see [Distribution](#distribution) below); the CLI cannot.
- **One lock, no parallelism.** `StorageEngine` is thread-safe through a single mutex held by every public method, so operations from different threads never run at the same time, and throughput does not grow with more threads ([benchmark_results/step3_5.md](benchmark_results/step3_5.md)). The lock costs about 15–20% on single-threaded reads. `MiniRedisService` has no lock of its own: this relies on every command being exactly one engine call.
- **TCP server scaling.**
  - One I/O thread does all socket work, which caps throughput at about 50–85k requests/s on the test machine.
  - `poll`/`WSAPoll` scans every open connection on each wake-up. With about 1000 open connections, throughput for the busy ones fell about 8× ([benchmark_results/thread_pool_and_tcp.md](benchmark_results/thread_pool_and_tcp.md)).
  - A connection's pipelined commands run one batch at a time.
  - Every command crosses threads twice, which costs far more than the command itself.
- **TCP protocol limits.**
  - Request lines are limited (1 MiB by default), and a longer line closes the connection.
  - There is no TLS, and authentication is optional (off by default). Without it, the TCP port gives anyone who can reach it full access, so it listens on 127.0.0.1 by default ([security.md](security.md)).
  - There is no per-client rate limit for commands; only the connection limit, the idle timeout, the per-connection output bound and the login throttle.
  - A `TcpServer` cannot be restarted; a new one must be created.
  - Graceful shutdown on `docker stop` (SIGTERM to PID 1) was run in a container: exit code 0 within about a second, for a single container and for every node of the Compose cluster ([testing.md](testing.md#linux-and-docker)).
  - Without an idle timeout (the default), a client that stops reading its responses keeps its connection slot until it disconnects or the server stops. Its memory stays bounded (1 MiB plus one batch of responses).
  - `MINIREDIS_TCP_MAX_CONNECTIONS` is not checked against the operating system's file-descriptor limit. Above that limit, `accept()` fails: the server backs off for 100 ms at a time, and the extra clients wait in the backlog without receiving the "server busy" error.
  - During shutdown, unsent responses get about one second.
- **TCP on macOS is unverified.** The POSIX socket code was built and tested on Linux (an Ubuntu 24.04 container) as well as Windows; macOS was not available ([testing.md](testing.md#linux-and-docker)).
- **The time source is called while the lock is held.** A custom time source passed to `StorageEngine` must be fast and must not call back into the same engine. The default (`steady_clock::now`) meets this.
- **Concurrency is tested, not proven.** The concurrency tests check results under many threads, and ThreadSanitizer on Linux reported no race in any test ([testing.md](testing.md#linux-and-docker)); TSan only sees the interleavings that actually ran, so this is evidence, not proof.
- **Security is basic** ([security.md](security.md#12-limitations)):
  - authentication is optional and off by default;
  - there is no TLS: terminate it at a proxy;
  - all users share one database, with no per-key permissions;
  - browser sessions are kept in memory, so a restart logs everyone out;
  - behind a proxy, the rate limit and the address throttle see only the proxy's address;
  - the local CLI never authenticates. CORS limits which *websites* may call the API from a browser; it is not access control.
- **Some limits are fixed.** Configuration covers ports, workers, limits, persistence, logging and security ([configuration.md](configuration.md)). The background expiry interval (100 ms), the TCP task queue capacity, the batch size (64 lines) and the per-connection output bound (1 MiB) are still fixed in code.
- **Key listing is paged.** `GET /api/keys` returns at most 1000 entries per request, in key order; the Key Browser shows up to 250 per page. The filter matches key names only, not values.
- **Memory figure is an estimate.** The GUI's "Memory Used" and the `estimated_memory_bytes` line of `INFO` are a model of the engine's heap use, labelled as an estimate. Only the process memory figure is measured, and it covers the whole server process.
- **No access log.** The servers log lifecycle events and errors, to standard error and optionally to a size-rotated file ([configuration.md](configuration.md#6-logging)). There is no per-command access log.

### Distribution

The cluster, replication and sharding are **experimental**: tested with real processes on one machine, but not with real networks, long runs or fault injection beyond what [testing.md](testing.md#cluster-tests) lists. In detail ([cluster.md](cluster.md#limitations), [replication.md](replication.md#limitations), [sharding.md](sharding.md#limitations)):

- **No general consensus.** Membership, failure detection and the shard map are spread by heartbeats, and node states are each node's own suspicion. There is no Raft or Paxos, no replicated log and no automatic failover. The one decision a majority makes is *who owns a replication group*: configured voters promise each epoch to one node and grant write leases ([replication.md](replication.md#coordinated-promotion)).
- **Manual failover can lose writes.** Replication is asynchronous unless `min_replicas` is set, and even then a write that timed out may exist on the primary only. Promoting a replica that is behind loses what it had not received. `PROMOTE` refuses when it knows of a more complete copy (the old primary's last report or another replica's heartbeat) and reports its offset and the loss; `ACCEPT-DATA-LOSS` overrides that (with `FORCE` as well for a replica that has no synchronised position). Writes the old primary never reported to any surviving node cannot be detected, so the reported loss is a lower bound.
- **Exclusive primaries need voters and rest on assumptions.** With `MINIREDIS_CLUSTER_VOTERS`, at most one primary per group accepts writes at a time, including when promotions race and when a replaced primary is partitioned or frozen (tested with real processes: [testing.md](testing.md#cluster-tests)). This holds only if:
  - the nodes' monotonic clocks run at about the same rate (a voter holds a lease 1.5 times as long as its primary trusts it; that margin is all there is for rate differences);
  - no primary runs in a virtual machine that is paused, snapshotted and restored, or live-migrated while MiniRedis runs (leases use a clock that keeps counting during host sleep, `CLOCK_BOOTTIME` on Linux and `QueryInterruptTimePrecise` on Windows, but a hypervisor can stop or step every clock of a guest; on other systems the fallback clock may also stop during sleep). A stopped process is fine (tested);
  - no write stalls *inside* its commit (the few microseconds between the ownership check and the end of the change, under the engine lock) for longer than half a lease;
  - every voter keeps its `votes.state` (a missing file on a voter that has voted, and a damaged file, stop the node from starting; a directory restored as a whole from an old backup cannot be detected and may let the voter promise an epoch twice);
  - the voter list is the same on every node (checked: a mismatch is refused) and changes only offline: every voter with the old list is stopped before any starts with the new one. A rolling change can create two independent majorities.
- **What voters do not cover.** Reads are not leased, so a replaced primary (and replicas still following it) may serve stale reads until it steps down. Fewer than a majority of voters reachable means no promotion and no writes (tested). A write is checked at its commit point, under the engine lock, and is refused there without any change when the lease has ended; a write that passed that point is committed and acknowledged even if the lease ends before the reply is sent. A promotion that won its election and then crashed leaves the group without a writable primary until `CLUSTER PROMOTE` is run again (on the old primary it reclaims the lease). There is no automatic failover: voters only decide between promotions an administrator started.
- **Without voters, two primaries are possible.** `CLUSTER PROMOTE` then needs `UNCOORDINATED`, which means the administrator guarantees that the old primary is stopped and no other promotion runs. Two uncoordinated promotions at the same moment both reach the same epoch and neither steps down. The restart and minority fences narrow the window, but a primary that is cut off still accepts writes until its failure timeout expires.
- **Replica reads can be stale** (by design, within `replica_max_lag` with the default `synced` policy).
- **Server-side forwarding, not redirects.** A node forwards a command to the slot's owner and returns the answer. This costs an extra hop (measured: [benchmark_results/cluster.md](benchmark_results/cluster.md)). There is no `MOVED`/`ASK` client protocol, so Redis cluster clients do not work.
- **Keyless commands are local.** `DBSIZE`, `FLUSHDB`, `INFO`, `GET /api/keys` and the Key Browser act on the node the client is connected to.
- **Writes to migrating slots pause.** During a migration, writes to those slots get `TRYAGAIN`; reads keep working.
- **The cluster bus is authenticated, not encrypted or integrity-protected.** Authentication is not transport security: an attacker on the network path can read everything and could alter coordination messages after the handshake. Keep it on a private network.
- **Migration crash recovery relies on the source's own disk.** The source records the commit in `migration.state` and its shard map before deleting anything; a source whose data directory is lost during a migration loses that record (as it loses its data).
- **Shard map versions are compared, not agreed.** A migration bases its new map on the newest version the members report and refuses when they disagree, but two administrators migrating different slots on different nodes at the same instant can still produce two maps of the same version; that is detected as a conflict and keyed commands are refused until an administrator resolves it (tested).
- **At most 64 nodes**, one shard map version history (no rollback command), and no automatic rebalancing (`CLUSTER REBALANCE` is run by an administrator).

### Verification
- The project was built and tested with GCC 16.2 on Windows (MSYS2/MinGW-w64) and with GCC 13.2 in an Ubuntu 24.04 container under Docker Desktop on the same laptop. Clang, MSVC, macOS and Linux on real hardware are unverified.
- ThreadSanitizer and AddressSanitizer/LeakSanitizer/UBSan ran on Linux only, with no report; Valgrind was not run ([testing.md](testing.md#linux-and-docker)).
- The `Dockerfile` and the Compose cluster were built and run once on this machine (start-up, routing, restarts, a kill, a manual failover, graceful stop); not on a real container platform, and not for long ([testing.md](testing.md#linux-and-docker)). The Linux lease clock (`CLOCK_BOOTTIME`) and process suspension with `SIGSTOP` ran in the cluster tests; host sleep did not.
- Host sleep, hibernation and virtual machine pauses were not tested; only process suspension was.
- The cluster was tested only with all nodes on one machine over loopback.
- Performance figures come from a single laptop ([performance.md](performance.md#12-measurement-limitations)); cluster figures have all nodes and clients on the same cores ([benchmark_results/cluster.md](benchmark_results/cluster.md)).

## Future scope

These are **possible future improvements, not implemented features.** They are listed roughly from the simplest to the most involved. TTL, LRU eviction and engine thread safety, listed here before, are now implemented (Steps 3–5), as are a thread pool and a TCP server, and the removal of the service-layer mutex.

| Area | Possible work | Notes |
|---|---|---|
| More TTL commands | `PEXPIRE`, `PTTL`, `EXPIREAT`, `SET ... PX` | The engine already stores deadlines with full precision |
| Memory limit refinements | A command to change the limit at run time, other eviction policies, shrinking the bucket array after many deletions | The engine API `setMaxMemory` already exists |
| Copy-on-write snapshots | Snapshot without copying the whole store first (Redis uses `fork()`) | Needs a versioned or immutable data structure, since Windows has no `fork()` |
| Consensus and automatic failover | Raft for membership, epochs and the shard map; automatic promotion with a quorum | Replication, manual promotion with epochs and fencing exist; without consensus, automatic failover would risk two primaries |
| Client redirects | `MOVED`/`ASK` replies and a cluster-aware client, instead of server-side forwarding | Would remove the extra hop and allow Redis cluster clients |
| Online writes during migration | Copy-on-write migration or `ASK`-style redirects, instead of pausing writes to the slots being moved | Writes to those slots currently get `TRYAGAIN` |
| Scalable TCP I/O | `epoll` (Linux) or I/O completion ports (Windows) instead of `poll`; several I/O threads, each with its own connections; running trivial commands on the I/O thread | `poll` is O(open connections) per wake-up; one I/O thread is the measured throughput ceiling |
| Built-in TLS | TLS for HTTP, RESP and the cluster bus (OpenSSL), with certificate reloading | Authentication exists; without TLS, passwords cross the network in clear text unless a proxy encrypts them |
| Finer-grained concurrency | Lock striping or a concurrent map instead of the engine's single mutex | Only worth it with measured contention. A readers–writer lock would not help much: reads also update LRU order and may remove expired keys, so they write |
| Sanitizers in CI | Run the TSan and ASan/UBSan builds on Linux for every change | Run by hand once ([testing.md](testing.md#linux-and-docker)); nothing runs them automatically |
| Per-user databases and key permissions | One database per user, or key-prefix permissions per role | All users currently share one database |
| Key listing | Paging, prefix search and a server-side count per page in `GET /api/keys` | The current listing stops at 1000 entries |
| Fuller Redis protocol | Inline commands, RESP3, more Redis commands | The RESP2 subset ([protocol.md](protocol.md)) covers MiniRedis' own commands only |
| More commands and types | e.g. key listing, `INCRBY`, lists, quoted values for `MSET` | Each needs a command-table row, processor and storage changes, plus tests |
| Use entry versions | Show versions (e.g. an `OBJECT VERSION`-style command) or build optimistic `WATCH`-style checks on them | The engine already maintains them |
| Benchmarking | CI runs, Linux measurements, comparison with Redis, ASan/LSan/TSan builds on Linux | Would improve confidence in performance and memory safety |
| API refinements | Make the `CLI` constructor take `const Parser&`, consistent with how it stores the parser | A small public API change, deliberately not made in the documentation phase |
