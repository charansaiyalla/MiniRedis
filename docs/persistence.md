# Persistence: append-only file, snapshots and recovery

MiniRedis keeps its data in memory. With persistence enabled, it also
records every change on disk. After a restart, a crash or a power cut it
rebuilds the same data. This document covers four things:

- what is stored, and how;
- what "the write succeeded" means under each sync policy;
- how recovery treats damaged files;
- how to configure and operate it.

Persistence is **off by default**, so the behaviour of earlier versions is
unchanged. Turn it on with `MINIREDIS_PERSISTENCE=on`.

## 1. Overview

```
 client ──► CommandProcessor ──► StorageEngine ──(journal, under the engine lock)──► AOF buffer
              │   ▲                                                                    │
              │   └── WriteGate: refuse if persistence failed;           writer thread │ write() + fsync
              │       in "always" mode wait for the fsync                              ▼
              │                                                 data/appendonly.<n>.aof
              │
              └── maintenance thread: snapshot ──► data/dump.mrdb.tmp ──rename──► data/dump.mrdb
                                                   (then deletes the AOF segments it covers)
```

The design has three parts:

- **Append-only file (AOF).** Every write command becomes one record,
  appended to the current segment file `appendonly.<n>.aof`.
- **Snapshot.** A complete copy of the data, written to `dump.mrdb`. A
  snapshot makes the AOF segments before it unnecessary, so they are
  deleted. This is the AOF rewrite, or compaction.
- **Recovery.** At start-up the server loads the snapshot, then replays the
  segments written after it. No client is served until that has finished.

All of the code is in `include/persistence/` and `src/persistence/`:

| Unit | Role |
|---|---|
| `FileIo` | Files with real `fsync`; atomic replace; directory lock; CRC-32; disk-full fault injection for tests |
| `Format` | Encoding and validation of AOF records and snapshots |
| `PersistenceManager` | Recovery, the writer and maintenance threads, snapshots, the write gate, status |

`StorageEngine::setJournal` is the hook into the engine. Under its own lock,
the engine reports each write operation's changes as one group:

- `Set`: key, value, version and remaining TTL;
- `Delete`: including keys evicted by the memory limit;
- `Clear`;
- `Expire`;
- `Persist`.

Because this happens under the engine lock, the order in the AOF is exactly
the order in which the changes took effect.

## 2. Which commands are recorded

Each command is classified once, in `CommandInfo::writes`
(`src/parser/CommandTable.cpp`).

| Recorded (write) | Not recorded (read or meta) |
|---|---|
| `SET`, `DELETE`, `MSET`, `INCR`, `DECR`, `EXPIRE`, `PERSIST`, `CLEAR`, `FLUSHDB` | `GET`, `EXISTS`, `MGET`, `TTL`, `SIZE`, `DBSIZE`, `PING`, `INFO`, `COMMANDS`, `HELP`, `QUIT`, `EXIT` |

The AOF stores the **effect** of a command, not its text:

- `INCR` is stored as a `Set` of the new value.
- An `MSET` is one record holding every pair, so a crash can never leave
  half of it applied.
- A write command that changes nothing writes nothing. Examples: `DELETE` of
  a missing key, and `PERSIST` of a key without a TTL.
- Keys removed because their TTL ran out are not recorded. Every stored
  expiry is an absolute time, so recovery drops those keys on its own (see
  section 6).
- Keys evicted by `MINIREDIS_MAX_MEMORY` **are** recorded, as deletions.
  After a restart the same keys are gone.

## 3. Durability: what an acknowledgement means

A write passes through four stages:

1. **Applied in memory.** The engine has changed. Other clients see it
   immediately.
2. **Appended.** The record is encoded into the in-process AOF buffer.
3. **Written.** The writer thread has passed it to the operating system
   with `write()` / `WriteFile`. It is now in the OS page cache. It
   **survives a crash of the MiniRedis process**, but not a crash of the
   machine or a power cut.
4. **Synced.** `fsync` / `FlushFileBuffers` has returned. The data is on
   the storage device and **survives a power cut**, as far as the device
   honours flushes.

`MINIREDIS_AOF_FSYNC` decides when a client gets its reply and when stage 4
happens:

| Policy | Reply sent after | Syncs | Can be lost on a machine crash | Can be lost on a process crash |
|---|---|---|---|---|
| `always` | stage 4 (synced) | after every batch of writes | nothing acknowledged | nothing acknowledged |
| `everysec` (default) | stage 1 (the write is queued) | once per second | about the last second | at most the few writes not yet passed to the OS (normally a few milliseconds' worth) |
| `no` | stage 1 | never explicitly; the OS flushes when it decides, often within ~30 s | an unbounded but usually short window | as for `everysec` |

**`always` uses group commit.** A write command's reply waits, outside the
engine lock, until its record has been synced. A single `fsync` covers every
record that arrived while the previous one was running. More concurrent
clients therefore give more throughput (see section 9).

**The trade-off.**
- `always` is the only policy where an acknowledged write cannot be lost.
  It costs one device flush per batch: hundreds of microseconds on an SSD,
  several milliseconds on a hard disk.
- `everysec` costs almost nothing per write. It can lose about a second of
  acknowledged writes if the **machine** fails. This is the usual choice,
  and the one Redis itself recommends.
- `no` is for data you could rebuild anyway.

**A failure is never reported as success.**
- If writing or syncing fails (disk full, I/O error, permissions), the
  manager records the failure and logs it as an error.
- Every later write command is refused before it runs. The message is
  "Persistence failure (…); write commands are refused until the problem is
  fixed and the server restarted."
- A command that was applied but could not be written gets an error reply
  instead of its normal reply: "The change was applied in memory but could
  not be persisted (…)".
- Reads keep working. The health component `persistence` reports `down`.
- A partial write is cut back to the last whole record.

Restarting the server is the recovery path. It recovers exactly what reached
the disk.

**Backpressure.** If the disk cannot keep up, the AOF buffer grows to a cap
(64 MiB). Writers then wait until the writer thread drains it, so memory
does not grow without bound.

## 4. File formats

All integers are little-endian. Keys and values are length-prefixed, so any
byte (NUL, CR, LF, non-UTF-8) is stored exactly. Checksums are CRC-32
(IEEE 802.3, the zlib polynomial).

**AOF segment**, `appendonly.<n>.aof`:

```
header   "MRDBAOF1"  u32 format=1  u64 segment-number  u32 crc32(previous 20 bytes)
record   'R'  u32 payload-length  u32 crc32(payload)  payload
payload  u64 sequence  u32 count  count × mutation
mutation u8 kind  u64 version  i64 expires-at-unix-ms (INT64_MIN = none)
         u32 key-length key  u32 value-length value
```

**Snapshot**, `dump.mrdb`:

```
"MRDBSNP1"  u32 format=1  u64 covers-segment  u64 last-sequence  u64 last-version
i64 created-at-unix-ms  u64 count
count × (u64 version  i64 expires-at-unix-ms  u32 key-length key  u32 value-length value)
u32 crc32(everything above)
```

- **Order.** Entries are stored least recently used first. After recovery,
  LRU eviction picks the same keys it would have picked before.
- **Versions.** Each key's version (Step 2) is kept, and so is the engine's
  version counter. Versions never go backwards across a restart.
- **Format version.** Both files carry one. A file from an incompatible
  version is refused with a clear message; it is never misread.

## 5. Snapshots and AOF compaction

A snapshot is taken in four cases:
- every `MINIREDIS_SNAPSHOT_INTERVAL` seconds, if anything changed;
- when the AOF written since the last snapshot exceeds
  `MINIREDIS_AOF_REWRITE_SIZE`;
- at a clean shutdown;
- through `PersistenceManager::snapshotNow()`.

The steps are:

1. **Consistent view.** Under the engine lock, the data is copied, and **at
   the same instant** the AOF switches to a new segment `n+1`. The snapshot
   therefore contains exactly the changes in segments `≤ n`, recorded as
   `covers-segment`. Writes continue during the rest of the snapshot.
2. **Temporary file.** The copy is written to `dump.mrdb.tmp` and synced.
3. **Atomic replace.** The temporary file is renamed over `dump.mrdb`:
   - on Windows, `MoveFileExW` with `MOVEFILE_REPLACE_EXISTING |
     MOVEFILE_WRITE_THROUGH`;
   - on POSIX, `rename`, then an `fsync` of the directory.

   At every instant, `dump.mrdb` is either the complete old snapshot or the
   complete new one.
4. **Compaction.** Segments `≤ n` are deleted.

A failure in steps 2–4 leaves the old snapshot and every AOF segment in
place, so nothing is lost. The health component `persistence` becomes
`degraded`, and the maintenance thread retries after 60 seconds.

**Memory.** The copy in step 1 temporarily needs about as much memory as the
data itself. Redis avoids this with `fork()` and copy-on-write, which
Windows does not offer. See section 10.

## 6. Recovery

Recovery runs before any server accepts a client. Every case below has a
test in `tests/persistence/PersistenceTest.cpp`.

| Situation | Behaviour |
|---|---|
| Data directory missing | Created; the server starts empty |
| No snapshot, no AOF | The server starts empty |
| Empty AOF file, or a header cut short | Accepted; a warning if bytes were discarded |
| **Incomplete last record** (crash during a write): a short header or payload, or a checksum mismatch on the very last record of the last segment | The torn tail is cut off (the file is truncated) and logged as a warning. Every complete record before it is applied |
| **Corrupt record in the middle** (bad checksum, bad marker or length, with more data after it), or damage in a segment that is not the last | **Start-up fails** with the file, offset and number of bytes affected. Data that follows the damage is never silently dropped. To accept the loss, start once with `MINIREDIS_AOF_TRUNCATE_CORRUPT=yes`: the valid prefix is kept, the rest is cut off, and later segments are renamed to `*.discarded` (kept for inspection) |
| Snapshot fails its checksum, is truncated, or is not a snapshot | **Start-up fails.** Restore it from a backup, or move it away to start without it |
| Snapshot or AOF of an incompatible format version | **Start-up fails** and names the version |
| Keys whose expiry passed while the server was down | Dropped and counted (`expiredDropped` in the log) |
| Duplicate or out-of-order records (sequence number not above the last applied one) | Skipped and counted |
| Interrupted snapshot (`dump.mrdb.tmp` left behind) | The temporary file is deleted; the previous snapshot and the AOF are complete |
| Interrupted compaction (segments the snapshot already covers still present) | Those segments are deleted without being replayed |
| Recovered data larger than `MINIREDIS_MAX_MEMORY` | **Start-up fails** and names both sizes. Nothing is evicted silently; raise the limit |
| Data directory in use by another MiniRedis process | **Start-up fails** (`LOCK` file held exclusively) |

**Why the last record is special.**
- When the process or the machine crashes during a write, only the end of
  the last segment can be incomplete. Earlier segments were synced and
  closed before the writer moved on.
- Damage anywhere else means the file was changed by something other than a
  crash: a disk fault, or a manual edit. Ignoring it would silently lose the
  records that follow.

**TTLs.** Expiry times are stored as absolute wall-clock times (Unix
milliseconds). A key that had 60 s left, restored 10 s later, has about 50 s
left. A key restored after its expiry is dropped. If the system clock is
changed while the server is down, expiries move with it.

The log reports what was found. For example:

```
INFO [persistence] Recovered 200000 keys in 184 ms (snapshot: 200000 entries; 20000 AOF records from 1 segments; 0 expired while down)
```

## 7. Configuration

All settings are environment variables. The same variables apply to
`MiniRedis` (the CLI), `MiniRedisTcpServer` and `MiniRedisServer`.

| Variable | Default | Meaning |
|---|---|---|
| `MINIREDIS_PERSISTENCE` | `off` | `on`/`off` (also `yes`/`no`, `true`/`false`, `1`/`0`) |
| `MINIREDIS_DATA_DIR` | `data` (relative to the working directory) | Where the files go. Created if missing; must be writable. One process per directory |
| `MINIREDIS_AOF_FSYNC` | `everysec` | `always`, `everysec` or `no` (section 3) |
| `MINIREDIS_SNAPSHOT_INTERVAL` | `300` | Seconds between snapshots when data changed; `0` disables periodic snapshots |
| `MINIREDIS_AOF_REWRITE_SIZE` | `64mb` | AOF growth that triggers a snapshot (`kb`/`mb`/`gb` suffixes); `0` disables |
| `MINIREDIS_AOF_TRUNCATE_CORRUPT` | `no` | `yes` lets recovery discard a corrupt record and everything after it (section 6) |

An invalid value stops start-up with a message naming the variable. Nothing
falls back to a default silently.

Example:

```powershell
$env:MINIREDIS_PERSISTENCE = "on"; $env:MINIREDIS_AOF_FSYNC = "always"; .\build\MiniRedisTcpServer.exe
```

The start-up banner states the setting, for example `Persistence: on (data
directory data, fsync always)`. With persistence off it says the data is
lost when the server stops.

## 8. Operation

- **Shutdown.**
  - The servers stop first, so no new writes arrive. The manager then takes
    a final snapshot, flushes and syncs the AOF, and closes.
  - On a hard kill (`kill -9`, Task Manager) none of that happens. Recovery
    replays the AOF instead; the crash tests in section 9 do exactly that.
- **Docker.** The image sets `MINIREDIS_DATA_DIR=/data` and makes `/data`
  writable by the server's user. Mount a volume there, or the data is lost
  with the container:

  ```
  docker run -e MINIREDIS_PERSISTENCE=on -v miniredis-data:/data -p 8080:8080 miniredis
  ```

  `docker stop` sends SIGTERM, which triggers the final snapshot. For large
  data sets, give it time with `--stop-timeout`.
- **Backups.** Copy `dump.mrdb` right after a snapshot, or copy the whole
  directory while the server is stopped. A copy taken while the server runs
  can catch a segment mid-write; recovery treats that as a torn tail.
- **Status.**
  - `GET /api/health` includes a `persistence` component: `ok`; `degraded`
    if the last snapshot failed; `down` if writes are being refused.
  - `GET /api/stats` has a `persistence` object: policy, segment, bytes
    since the last snapshot, the written and synced sequence numbers, last
    sync and snapshot times, snapshot count and failures, and the recovery
    summary.

## 9. Tests and measurements

**Tests.** `tests/persistence/PersistenceTest.cpp` (CTest `Persistence`) has
23 tests, 24 in the HTTP build:

- **Formats.** Binary-safe round trips. Every truncation of the last record
  is treated as a torn tail. A single flipped bit anywhere in a snapshot is
  detected. Damaged headers and records, and incompatible versions, are
  rejected.
- **Recovery.** Every row of the table in section 6, plus:
  - versions and TTLs survive;
  - evictions are replayed;
  - LRU order survives a snapshot;
  - six threads writing while snapshots run back to back lose nothing.
- **Write gate.**
  - With `always`, every acknowledged write is synced.
  - Reads and no-op writes add no records.
  - After shutdown, writes are refused.
  - An injected disk-full error makes the failing write and every later one
    report an error. Reads keep working, and the file keeps only whole
    records.
- **Crash and restart of the real executables, killed without warning.**
  - Writes over RESP, then a kill; after the restart they are read back over
    RESP, including binary values, a counter and a TTL.
  - In the HTTP build: a write over HTTP is read back over TCP, and a write
    over TCP is read back over HTTP.
  - Writes through the CLI, then a restart of the CLI.

**Measurements.** From `benchmarks/PersistenceBenchmark.cpp`, Release build,
SSD. Full numbers are in `docs/benchmark_results/persistence.md`.

| Policy | 1 thread ops/s | 8 threads ops/s |
|---|---|---|
| off | ~1.9 M | ~0.84 M |
| no | ~360 k | ~250 k |
| everysec | ~440 k | ~225 k |
| always | ~3.2 k | ~9.6 k (group commit) |

These numbers measure the engine without the network:
- Encoding a record costs roughly 2 µs per write.
- `always` is bound by the device's flush latency.

Against the real server over RESP:
- With one client, `everysec` is within noise of no persistence (about
  15–16 k SET/s).
- With 8 clients it costs about 16% (28 k against 34 k SET/s).
- `always` gives 2.2 k SET/s with one client and 10 k with eight.
- A snapshot of 200,000 keys takes about 0.17 s.
- Recovery of 200,000 keys takes about 0.2 s, whether from a snapshot or
  from the AOF alone.

## 10. Limitations

- **Snapshot memory.** A snapshot copies the data, so it temporarily needs
  about twice the memory. There is no `fork()`/copy-on-write as in Redis.
- **Stalls under `always`.** While waiting for a slow disk, a write command
  holds a worker thread. With the 64 MiB buffer cap full, writes wait while
  holding the engine lock, and so stall reads too.
- **Restart required.** After a persistence failure, write commands stay
  refused until the server is restarted. There is no automatic re-arming.
- **No replication.** A single disk is a single point of failure.
- **Device trust.** A flush is only as durable as the device makes it.
  Consumer disks with volatile write caches can still lose synced data on a
  power cut.
- **Linux code paths: tested in a container.** The POSIX paths (`fsync` of
  the directory, `flock`) passed every persistence test in an Ubuntu 24.04
  container, but on a RAM disk (tmpfs), where `fsync` proves nothing about
  durability; the Compose cluster's kill-and-recover run used a named volume
  on the Docker VM's disk ([testing.md](testing.md#linux-and-docker)).
