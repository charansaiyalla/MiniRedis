# Sharding

A sharded cluster splits the key space into **16384 hash slots** and gives each slot to one primary. Every key belongs to exactly one slot, so to exactly one primary (and that primary's replicas). Clients can send any command to any node: the node forwards it to the owner and returns the owner's answer. Sharding needs clustering on ([cluster.md](cluster.md)).

**Status: experimental.** Routing is deterministic and verified by multi-process tests with three nodes, including crashes during migration. There is no consensus on the shard map: conflicting maps are detected and refused, not resolved automatically.

- [Hash slots](#hash-slots)
- [Setting up the slots](#setting-up-the-slots)
- [Routing](#routing)
- [Multi-key commands and CROSSSLOT](#multi-key-commands-and-crossslot)
- [The shard map](#the-shard-map)
- [Migration](#migration)
- [Rebalancing](#rebalancing)
- [Failures](#failures)
- [Example: a three-node sharded cluster](#example-a-three-node-sharded-cluster)
- [Limitations](#limitations)

## Hash slots

```
slot = CRC16(key) mod 16384          (CRC-16/XMODEM, the same function and slot count as Redis Cluster)
```

If the key contains `{…}` with at least one character between the braces, only that part is hashed (a **hash tag**): `{user:42}:profile` and `{user:42}:cart` are in the same slot. The hash is fixed and portable (not `std::hash`), so every node, every platform and every restart computes the same slot. `CLUSTER KEYSLOT key` shows a key's slot, and `CLUSTER ROUTING key` shows its slot, owner and where the command would run.

## Setting up the slots

A new cluster has no shard map: every node holds its own data and nothing is routed. An administrator assigns the slots once, on any node:

```text
> CLUSTER SETUP
OK 16384 slots assigned to 3 primaries (shard map version 1)
```

`SETUP` splits the slots into equal contiguous ranges over the **healthy, unfenced primaries** this node knows (itself included), sorted by node id, and publishes map version 1 to every member. It refuses when a map already exists, and when any of those nodes holds keys that the new map would give to another node. Such keys would become unreachable: the check prevents that silent data loss. Set the slots up on empty nodes, or move data in afterwards.

## Routing

Every keyed command (`SET`, `GET`, `DELETE`, `EXISTS`, `EXPIRE`, `TTL`, `PERSIST`, `INCR`, `DECR`, `MGET`, `MSET`) is routed the same way on every protocol: CLI, line protocol, RESP and `POST /api/command`. Routing happens in the service layer that all of them share, so they cannot disagree.

1. The node computes the slots of the command's keys and looks up their owner in its shard map.
2. If **it is the owner** (or a replica of the owner, for reads), it executes the command locally. A replica forwards **writes** to its primary like any other forward, so a client connected to a replica gets the primary's answer.
3. Otherwise it **forwards** the command over the cluster bus (`FORWARD <map version> <command>`) and returns the owner's reply unchanged.
4. The owner checks again that it owns the slots in **its** map. If the sender's map is older and the owner disagrees, it answers `STALEMAP` without executing. The sender then pulls the newer map and retries **once**.

A forward that fails *before* it was sent is reported as `CLUSTERDOWN Cannot reach the node that owns this key …`. A forward that was sent but got no answer is reported as `CLUSTERDOWN … did not answer; the command may or may not have been executed`, and it is **never retried automatically**, because retrying a non-idempotent command such as `INCR` could apply it twice.

**Keyless commands act on the node that receives them**: `SIZE`/`DBSIZE`, `CLEAR`/`FLUSHDB`, `INFO`, `PING`, and `GET /api/keys` and `/api/stats` over HTTP report or change **that node's** data only. To clear a whole sharded cluster, run `FLUSHDB` on every primary.

## Multi-key commands and CROSSSLOT

`MGET` and `MSET` are allowed when all their keys belong to the **same owner**, and they are then atomic, because they execute on one node under its engine lock. If the keys belong to different owners, the command is refused before anything changes:

```text
> MSET a 1 b 2
Error: CROSSSLOT Keys in request don't hash to the same shard (slots 3300, 15495 have different owners); use a {hash tag} to keep related keys together.
> MSET {u1}.name Al {u1}.age 30
OK
```

This is a little more permissive than Redis Cluster, which requires the same *slot*. Use hash tags anyway, so that related keys stay together when slots move.

## The shard map

The map lists the owner of every slot as ranges, with a **version** (raised by every change) and a **content hash** (CRC-32 of the encoding). It is stored in `shards.map` in the cluster directory (atomic replace, fsync) and survives restarts.

- **Propagation.** Every heartbeat carries the sender's map version and hash. A node that sees a newer version pulls the map from that member. A node that changes the map (setup, migration commit, promotion) also pushes it to every member.
- **Stale routing.** A node with an older map may forward to the wrong node. The receiver re-checks against its own map and answers `STALEMAP`, so a stale map never executes a command on a node that does not own the key.
- **Conflicts.** Two maps with the **same version and different contents** can only come from administration done apart (for example two partitions each running `SETUP`). A node that sees one sets `cluster_shard_map_conflict:1`, logs an error, reports `fail` health, and refuses **every** keyed command with `CLUSTERDOWN The shard map is in conflict …`. It never guesses which map is right, and it refuses to migrate until the conflict is gone.

### Resolving a shard map conflict

1. Find the nodes on each side: `CLUSTER INFO` shows the conflict detail (both hashes and the other node), and `CLUSTER SHARDS` shows each node's map.
2. Decide which map is right. Keys stored under the wrong map may need to be exported first (`GET` on that node, or its snapshot file), because they live on a node that the right map may not route them to.
3. Stop each node whose map is wrong, delete `shards.map` from its cluster directory, and start it again. It pulls the right map from the others.
4. The conflict ends on every node once no member reports the conflicting version any more. A stopped node keeps its last report, so the conflict only clears once the node has restarted with the right map, or after you `CLUSTER FORGET` it.

The process test `malformed bus messages and shard map conflicts` follows exactly this procedure.

## Migration

`CLUSTER MIGRATE <ranges> <target-id>` (admin) moves slots owned by the node that runs it to another primary. Ranges are like `0-99,200,300-310`. Migration is a controlled, resumable state machine:

| Phase | What happens | If it fails here |
|---|---|---|
| **preparing** | The source marks the slots *migrating*: new writes to them get `TRYAGAIN` (reads continue). Writes already admitted finish first: the source takes an exclusive write barrier. The target checks it is an unfenced primary that holds its write lease (with voters: [replication.md](replication.md#coordinated-promotion)), records the incoming migration, and deletes any leftovers in those slots. | abort |
| **copying** | The source sends the keys of those slots in batches (2000 keys or 4 MiB), encoded like AOF records with absolute expiry times. The target checks each record's checksum, that every key is in the migrating slots, and that it is still an unfenced primary with its write lease. | abort |
| **verifying** | Both sides compute the count and a checksum (sum of CRC-32 of key and value) of the keys in those slots, ignoring keys that expire within the next 5 seconds. They must match. Before the target answers, it forces its persistence to disk (whatever the AOF sync policy) and, with `min_replicas`, waits until its replicas acknowledged the imported records; it answers only while it is still an unfenced primary with its write lease. So the target **accepts responsibility** for the keys only once they are durable on it. | abort |
| **committing** | The source checks that it is still a primary with its write lease (a replaced source must not hand its slots away). It pulls the newest shard map from the members and bases the new version on it (`newest + 1`), so a map published elsewhere meanwhile (another migration, a promotion) is not overwritten; if the members disagree, or the map changes under it, it aborts. It records the new map version in `migration.state` (fsync), then installs the new map (target owns the slots) under the exclusive barrier; **installing the map is the commit point**. If the map cannot be installed, the migration aborts and the source keeps everything. It pushes the map to the target and every member. | before the commit point: abort; after it: resume after restart (see below) |
| **cleaning** | The source deletes its copy of the moved keys. | resume |
| **done** | | |

On **abort**, the source clears the migrating flags (it still owns the slots and all their data, so writes continue at once), enters **aborting**, and tells the target to delete its partial copy. It retries that message with backoff until the target answers, even across restarts of either side. Meanwhile it refuses new migrations, so a later transfer can never overtake the abort. The target deletes only keys in slots it does not own.

**The source never deletes data before the target has verified the copy and the new owner is recorded.** Crashes are covered:

| Crash | Recovery |
|---|---|
| Source dies before committing | At restart it finds `migration.state` without a new version: it still owns the slots and their data. It aborts (`interrupted by a restart … aborted`) and has the target discard its copy. |
| Source dies after recording the new version, before installing it | At restart it finds the recorded version but still owns the slots in its saved map: the commit point was not reached. It aborts (`interrupted by a restart before the new shard map was installed`) and has the target discard its copy. |
| Source dies after installing the new map | At restart its saved map already gives the slots to the target. It publishes the map and only then deletes its copies (`cleaning`). If deleting fails it keeps the record and retries at the next restart. |
| Target dies during copying | The source's next batch fails: abort. The source keeps the data and retries the discard message until the target is back. |
| Target dies after the commit | The new map is already recorded on the source and pushed. The target loads its copy from its own persistence when it restarts, pulls the map, and serves the slots. Until then the slots are `CLUSTERDOWN`. |

The process test `migration survives a crash of either side` kills the target, and then the source, in the middle of copying 20,000 values of 4 KiB. Each time it checks that no key is lost or duplicated, and then completes the same migration. The process test `migration interrupted at each point of its commit` halts the source exactly after the target confirmed its copy, after the commit was recorded, and after the new map was installed (through a test-only fault hook, `MINIREDIS_TEST_MIGRATION_HALT`, which must never be set outside tests), restarts it, and checks the outcome above each time: the first two end with the source owning every key, the third with the target owning every key, and in no case is a key lost or owned twice.

`CLUSTER MIGRATIONS` lists the running migration and the last 20 with their phase, keys and bytes copied, and any error. The GUI's Cluster page shows the same.

## Rebalancing

`CLUSTER REBALANCE` (admin), run on a primary, computes each primary's fair share of the slots (16384 divided by the number of healthy primaries) and migrates **this node's** surplus to primaries below their share, one migration at a time, stopping at the first failure. To rebalance a whole cluster, run it on each primary that owns more than its share. After adding a new empty primary, run it on the existing primaries.

## Failures

| Failure | Effect |
|---|---|
| A primary is unreachable | Commands for its slots get `CLUSTERDOWN … is unreachable`. All other slots keep working. `CLUSTER HEALTH` is `fail` (its keys are unavailable). |
| It comes back | It reloads its data and map from disk and serves its slots again. |
| A primary of a group fails and a replica is promoted | The promoted replica takes over the old primary's slots in a new map version, which it publishes. |
| A node's map is behind | `STALEMAP`, pull, one retry (see [Routing](#routing)). |
| Two maps of the same version differ | Conflict: every keyed command refused until resolved (see above). |

## Example: a three-node sharded cluster

Start three nodes as in [cluster.md](cluster.md#a-three-node-cluster) (node A on bus port 16381, B on 16481, C on 16581), then run commands on any of them. This is the output of a live run, through `MiniRedisClient 127.0.0.1 6381` (node A); node ids are random 40-hex-digit values, here A = `c8fd534e…`, B = `823fccf4…`, C = `14b6581e…`.

```text
> CLUSTER SETUP
OK 16384 slots assigned to 3 primaries (shard map version 1)
> CLUSTER SHARDS
shard_map_version:1
shard_map_hash:a8ab9dae
slots_assigned:16384
0-5461 14b6581e496a004c8369468e446c30c7e73013ff 127.0.0.1:16581 healthy
5462-10922 823fccf418c04fd82c0a03ef238f47cd2e3bf24c 127.0.0.1:16481 healthy
10923-16383 c8fd534e96a885bae9efa2dac46d3ee56d592b33 127.0.0.1:16381 myself
> CLUSTER KEYSLOT user:1000
1649
> CLUSTER ROUTING user:1000
slot:1649
hash_tag:-
map_version:1
owner:14b6581e496a004c8369468e446c30c7e73013ff
route:forward to 127.0.0.1:16581
> CLUSTER ROUTING {user:1000}.cart
slot:1649
hash_tag:user:1000
map_version:1
owner:14b6581e496a004c8369468e446c30c7e73013ff
route:forward to 127.0.0.1:16581
> SET user:1000 Alice
OK
```

`user:1000` is in slot 1649, owned by C, so A forwarded the `SET` to C and returned C's answer; `GET user:1000` through B returns `Alice` the same way. `{user:1000}.cart` has a hash tag, so it lands in the same slot. `SETUP` gives each primary an equal range, in the order of their ids.

To move slots 10923–11922 from A to B, run on A (the owner of those slots) with B's full id:

```text
> CLUSTER MIGRATE 10923-11922 823fccf418c04fd82c0a03ef238f47cd2e3bf24c
OK migration b19144881495 of slots 10923-11922 to 823fccf4 started; follow it with CLUSTER MIGRATIONS
> CLUSTER MIGRATIONS
b19144881495 slots=10923-11922 source=c8fd534e target=823fccf4 phase=done keys=24/24 bytes=985
> CLUSTER SHARDS
shard_map_version:2
shard_map_hash:34026061
slots_assigned:16384
0-5461 14b6581e496a004c8369468e446c30c7e73013ff 127.0.0.1:16581 healthy
5462-11922 823fccf418c04fd82c0a03ef238f47cd2e3bf24c 127.0.0.1:16481 healthy
11923-16383 c8fd534e96a885bae9efa2dac46d3ee56d592b33 127.0.0.1:16381 myself
```

While a migration runs, `CLUSTER MIGRATIONS` shows its phase (`preparing`, `copying`, `verifying`, `committing`, `cleaning`, `done`) and the keys copied so far.

When an owner fails, its keys are refused honestly and the rest keep working (same live run, after killing B):

```text
> CLUSTER HEALTH
fail
node 823fccf4 (127.0.0.1:16481) is unreachable
the owner of 6461 slots (823fccf4) is unreachable: those keys are unavailable
> GET key:1
Error: CLUSTERDOWN The node that owns this key (823fccf4, 127.0.0.1:16481) is unreachable.
```

After B restarted with its data directory, `CLUSTER HEALTH` was `ok` again and its keys were served; after all three nodes were killed and restarted, all 300 test keys were read back unchanged.

For a sharded cluster with replicas, give each primary its replicas (`MINIREDIS_CLUSTER_ROLE=replica`, `MINIREDIS_REPLICA_OF=<that primary's bus>`), as in [replication.md](replication.md#example-a-primary-with-two-replicas). `SETUP` assigns slots to primaries only.

## Limitations

- Keyless commands (`DBSIZE`, `FLUSHDB`, `INFO`, key listing over HTTP) see one node.
- Server-side forwarding adds a bus round trip for keys owned elsewhere (measured in [benchmark_results/cluster.md](benchmark_results/cluster.md)). There are no client-side redirects (`MOVED`/`ASK`).
- Writes to slots being migrated are paused (`TRYAGAIN`) for the whole copy and verification. That is the price of a migration that never loses or duplicates data. Migrate in small ranges to keep pauses short.
- Rebalancing moves one node's surplus at a time and does not plan cluster-wide moves.
- Shard map conflicts need an administrator.
