# Replication

A primary streams every change to its replicas. Replicas apply the changes in the same order, serve reads (optionally), and can be promoted by an administrator when the primary fails. Replication runs over the cluster bus, so it needs clustering on ([cluster.md](cluster.md)).

**Status: experimental.** Replication is asynchronous by default and failover is manual. Who may be a group's primary is decided by a majority of configured **voters** with epochs and write leases ([Coordinated promotion](#coordinated-promotion)): a small, purpose-built agreement on ownership, not a general consensus protocol, and it relies on the assumptions listed there. The exact guarantees are listed under [Consistency guarantees](#consistency-guarantees). Read them before relying on replicas for durability.

- [Configuration](#configuration)
- [How it works](#how-it-works)
- [Consistency guarantees](#consistency-guarantees)
- [Acknowledgement policy (min_replicas)](#acknowledgement-policy-min_replicas)
- [Reads on replicas](#reads-on-replicas)
- [Failover](#failover)
- [Coordinated promotion](#coordinated-promotion)
- [Restarts](#restarts)
- [Inspecting replication](#inspecting-replication)
- [Example: a primary with two replicas](#example-a-primary-with-two-replicas)
- [Limitations](#limitations)

## Configuration

| Variable | Default | Meaning |
|---|---|---|
| `MINIREDIS_CLUSTER_ROLE` | `primary` | Role at the **first** start. After that the role is stored in the cluster directory and changes only by `CLUSTER PROMOTE` or by stepping down. |
| `MINIREDIS_REPLICA_OF` | (none) | A replica's primary: its **cluster bus** address `host:port`. Required for a replica. |
| `MINIREDIS_REPL_BACKLOG` | `16mb` | Replication history kept in memory for replicas that reconnect (64 KB to 4 GB). |
| `MINIREDIS_MIN_REPLICAS` | `0` | Replicas that must acknowledge each write before it is reported successful. |
| `MINIREDIS_REPLICA_ACK_TIMEOUT` | `1000` | Milliseconds a write waits for those acknowledgements. |
| `MINIREDIS_REPLICA_READS` | `synced` | `deny`, `synced` (only while in sync) or `any` (possibly stale). |
| `MINIREDIS_REPLICA_MAX_LAG` | `5000` | How long a replica may go without catching up and still count as in sync. |
| `MINIREDIS_CLUSTER_VOTERS` | (none) | Comma-separated **node ids** whose majority decides promotions and grants write leases ([Coordinated promotion](#coordinated-promotion)). The same list on every node. Without it, `CLUSTER PROMOTE` needs `UNCOORDINATED`. |
| `MINIREDIS_CLUSTER_LEASE` | `3000` | Milliseconds a primary's write lease lasts after a majority of voters confirmed it (100 to 600000). It is renewed every quarter lease. |

## How it works

### The replication log

Every write operation in the storage engine produces a *group* of mutations (set, delete, expire, persist, clear). The engine hands each group to the persistence layer first and then to replication, while it still holds its lock, so groups are logged in exactly the order they took effect. One command is one group, and an `MSET` is applied atomically on the replica as well.

The primary's log is identified by a **replication id** (40 hex digits, a new one per history) and an **offset** (the group's sequence number, from 1). Records use the same binary-safe, CRC-checked encoding as the append-only file ([persistence.md](persistence.md)). Expiry times travel as absolute wall-clock times.

The log keeps the most recent records in memory, up to `MINIREDIS_REPL_BACKLOG` bytes (the **backlog**). Older records are dropped: a replica that needs them gets a full synchronisation instead. The backlog is not written to disk. After a restart the primary's data comes from its own persistence, and replicas that were behind synchronise again.

### Incremental synchronisation

A replica asks its primary for the records after its position (`FETCH replId offset`, a long poll). The request doubles as the acknowledgement of everything up to that offset. The replica checks that records arrive in sequence, applies each group, and asks again. A gap, a record from another history, or a checksum failure stops the stream and forces a full synchronisation. It never silently skips data.

### Full synchronisation

When the replica has no position, its history is not the primary's, or its offset is no longer in the backlog, the primary answers *full resync needed* and the replica copies everything:

1. **SYNCSTART.** The primary writes a consistent snapshot of its data to a file, with the same format and CRC as persistence snapshots. It records the log offset taken under the same engine lock as the snapshot, so the snapshot and the offset match exactly.
2. **SYNCREAD.** The replica downloads the file in 4 MiB chunks into a temporary file (`replica-sync.tmp`) in its cluster directory.
3. The replica **verifies** the whole file (format and checksum) before touching its data.
4. It **atomically replaces** its data set with the snapshot (`StorageEngine::replaceAll`, one lock), then continues incrementally from the snapshot's offset.
5. **SYNCDONE.** The primary deletes its snapshot file. Abandoned transfers are cleaned up after a timeout.

If the transfer fails half-way (network error, either side killed), the replica keeps its old data, the temporary file is discarded, and it tries again with backoff. The process tests crash a replica and check that the full synchronisation that follows restores every value.

### Replication groups and epochs

A primary and its replicas form a **group**, named after the group's first primary. Each promotion raises the **epoch**. When two primaries of the same group meet (for example the old primary comes back after a failover), the one with the lower epoch steps down: it becomes a replica of the newer primary and synchronises fully, discarding any writes it accepted that the new primary never saw. Replicas of the group follow a newer primary automatically.

## Consistency guarantees

These are the guarantees, stated as precisely as the implementation supports:

| Property | Guarantee |
|---|---|
| Order | A replica applies groups in exactly the primary's order. It never applies a later write without the earlier ones, and never applies an operation partially. |
| Atomicity | A multi-key write (`MSET`) is applied as one group on the primary and on replicas. |
| Durability with `min_replicas = 0` (default) | **Asynchronous.** A write is acknowledged once the primary applied it (and persisted it according to its fsync policy). A primary failure can lose the writes its replicas had not received yet. |
| Durability with `min_replicas = N` | A successful reply means at least N replicas had **received and applied** the write when the primary answered. It does not mean they fsynced it. If too few replicas acknowledge in time, the client gets a `NOREPLICAS` error saying the write *was applied on the primary* but is not guaranteed to survive a failover. The write is **not rolled back**. |
| Reads on the primary | Read-your-writes and linearizable for a single key while there is one primary. |
| Reads on a replica | Eventually consistent: they may be up to `replica_max_lag` behind (`synced` mode), or arbitrarily behind (`any` mode). |
| Failover | Manual. Promoting a replica loses every write the old primary acknowledged after the last record the replica received. The promotion message reports how many records the replica knew it was missing. |
| Split brain, with voters | **At most one primary per group may write at any moment**, under the assumptions of [Coordinated promotion](#coordinated-promotion) (clock rates, durable voter directories). Two promotions at once elect at most one node; a replaced primary stops acknowledging writes before its successor starts, even if it never hears of it. A replaced primary may still have the primary *role* for a moment (until it hears from its successor), but it refuses writes. Stale **reads** from it are possible in that moment. |
| Split brain, without voters | Reduced, not prevented: a primary in a minority partition, or restarted, fences its writes ([cluster.md](cluster.md#fencing)). Two primaries can overlap, and the one that steps down loses its writes from that window. Promotion then needs `CLUSTER PROMOTE UNCOORDINATED`. |

MiniRedis does **not** provide strong consistency across nodes, multi-key transactions across shards, automatic leader election, or a replicated log agreed by consensus. The voters agree only on *who owns a group's epoch*; the data itself is replicated asynchronously as described above.

## Acknowledgement policy (min_replicas)

With `MINIREDIS_MIN_REPLICAS=N`:

1. **Before** a write, the primary counts its *good* replicas: streaming incrementally (not in a full synchronisation) and heard from within `replica_max_lag`. With fewer than N it refuses at once and changes nothing:
   `NOREPLICAS Not enough good replicas to write: 0 in sync, 1 required (min_replicas).`
2. **After** the write, it waits up to `MINIREDIS_REPLICA_ACK_TIMEOUT` for N replicas to acknowledge the write's offset. If they do not:
   `NOREPLICAS The write was applied on the primary, but only 0 of the 1 required replicas acknowledged it within 1000 ms; it is not guaranteed to survive a failover.`

The second error is deliberately never turned into a success, and the write is never undone (undoing it could itself be lost or replicated). A client that gets it knows the outcome exactly: applied here, not confirmed elsewhere. Commands that change nothing (for example `DELETE` of a missing key) do not wait.

## Reads on replicas

A replica never applies a client's write itself. Without a shard map (no `CLUSTER SETUP`), writes to a replica are refused (`READONLY …; its primary is host:port`). With a shard map, a write of a key is routed like any other: to the owner of its slot, which for the replica's own group is its primary, so the client gets the primary's answer. Reads depend on `MINIREDIS_REPLICA_READS`:

| Mode | Reads are served |
|---|---|
| `deny` | never (`READONLY`) |
| `synced` (default) | while the replica is streaming and has caught up with its primary within the last `replica_max_lag` ms; otherwise `REPLICALAG` |
| `any` | always, possibly stale (for example while disconnected) |

## Failover

Failover is **manual**: MiniRedis never promotes a replica on its own. Suspicion-based failure detection cannot tell a dead primary from a slow or partitioned one, and an automatic promotion on a wrong suspicion creates two primaries.

To fail over:

1. Check that the primary is really down: `CLUSTER NODES` on the replicas shows it `unreachable`.
2. Pick the replica with the highest offset (`CLUSTER NODES`, or `CLUSTER REPLICATION` on each replica).
3. On that replica run `CLUSTER PROMOTE`. It:
   - refuses without voters, unless you add `UNCOORDINATED` (see [Coordinated promotion](#coordinated-promotion));
   - refuses if the primary still looks reachable (`… is still reachable; promotion refused to avoid two primaries`);
   - refuses if another node of the group is already a reachable primary (someone promoted it first);
   - refuses if this replica has no synchronised position: it never finished a synchronisation, or lost its position in a crash and has not resynchronised (it may hold no data, and the loss cannot be counted);
   - **refuses if this replica is behind** (see below);
   - with voters: asks them for a new epoch of the group; refuses unless a majority promises it, waits until the old primary's write lease has ended everywhere it was confirmed, and has its own first lease confirmed;
   - otherwise starts a **new replication history**, raises the epoch, becomes a primary, and reports its offset, how many records were lost, and (with voters) how many voters elected it.
4. The other replicas of the group see the new primary's higher epoch, follow it, and synchronise fully (a new history).
5. When the old primary comes back, it sees a newer primary of its group, steps down to a replica, and resynchronises. Writes it accepted that the new primary never saw are discarded. With the restart fence, it accepts none before it learns this.

`CLUSTER PROMOTE FORCE` skips the reachability refusal, and with voters it also replaces a primary that still holds a write lease: the voters promise the new epoch at once (so the old primary can no longer renew), and the promotion waits until the old lease has run out before it takes over. It does **not** accept data loss: a replica that is behind needs `ACCEPT-DATA-LOSS`, and a replica with no synchronised position needs both (`CLUSTER PROMOTE FORCE ACCEPT-DATA-LOSS`), because its loss cannot be counted. With `min_replicas 0`, writes the old primary acknowledges while the new one waits may not reach it; use `FORCE` when the old primary is unhealthy rather than merely slow. Without voters, use `FORCE` only when you are certain clients can no longer reach the old primary. Each promotion is counted (`miniredis_replication_promotions_total`) and logged. `CLUSTER UNFENCE` lifts the restart and minority fences only: it never gives a primary a write lease.

### Promoting a replica that is behind

A replica compares the offset it applied with the highest offset it knows of in the same replication history: the old primary's last FETCH reply and heartbeat, and the heartbeats of the other replicas. If that is higher, promoting it would lose acknowledged writes, so `CLUSTER PROMOTE` refuses and says exactly what it knows:

```text
> CLUSTER PROMOTE
Error: This replica is behind: it applied offset 51 of history 04ff2062eaa5d6862e571c28bbe8a8526cfaa77c, but replica 9ddaf546 (127.0.0.1:16581) is at offset 81. Promoting it would lose at least 30 acknowledged writes. Promote 9ddaf546 instead: it has offset 81. To promote it anyway, run CLUSTER PROMOTE ACCEPT-DATA-LOSS (add FORCE if needed).
```

(The format is the server's; the offsets in this example are illustrative. The integration test checks each part of this message.)

Promote the replica it names. If that one is gone too, and losing those writes is better than staying unavailable, an administrator can confirm the loss explicitly:

```text
> CLUSTER PROMOTE ACCEPT-DATA-LOSS
Promoted to primary at epoch 2 (new replication history 4b1d…). Applied offset 51; highest offset known in the old history 71; records lost: 20 (accepted by an administrator). Writes the old primary accepted but never reported are lost as well.
```

A promotion without loss reports it the same way (from a live three-node run):

```text
> CLUSTER PROMOTE
Promoted to primary at epoch 1 (new replication history 355ee7c513eb7bfe0960301383089e997b236bcd). Applied offset 231; highest offset known in the old history 231; records lost: 0. Writes the old primary accepted but never reported are lost as well.
```

A replica that crashed and has not resynchronised since has no position at all, and is refused even with one of the two options:

```text
> CLUSTER PROMOTE FORCE
Error: This replica has no synchronised position (it never completed a synchronisation, or lost its position in a crash) and may hold no data, so the writes a promotion would lose cannot be counted; promotion refused (CLUSTER PROMOTE FORCE ACCEPT-DATA-LOSS overrides).
```

The count is a lower bound. Writes the old primary accepted after its last report to any surviving node cannot be known, and are lost with any replica. MiniRedis never promotes a replica by itself, lagging or not.

## Coordinated promotion

Without coordination, each replica decides from its *own* view of the cluster whether a promotion is safe, so two replicas promoted at the same moment could both become primaries, and a primary cut off from the others could go on accepting writes after a replica replaced it. With **voters**, a majority decides instead. The rules are in `include/cluster/Coordination.hpp`; the protocol is small on purpose (two bus messages, `VOTE` and `LEASE`, and one file per voter).

### Setting it up

Pick an odd number of nodes, at least three, as voters (any nodes of the cluster: primaries, replicas, or nodes of other groups), and give **every** node the same list:

```bash
MINIREDIS_NODE_ID=<this node's id>            # fixed ids make the list easy to write before the first start
MINIREDIS_CLUSTER_VOTERS=<id 1>,<id 2>,<id 3>
MINIREDIS_CLUSTER_LEASE=3000                  # optional
```

Every vote and lease request carries a fingerprint of the list; a node with a different list is refused (`MISMATCH`), so two sets of voters never count majorities of different sets. With 3 voters one may be down; with 5, two. A node that is not listed still takes part (it can be a primary or be promoted); it just does not vote. `CLUSTER REPLICATION` shows `coordination:voters`, `voters`, `quorum`, `voter`, `lease_ms`, and on a primary `write_lease` (`valid`, `none` or `superseded`), `lease_ms_left` and `lease_confirmed_by`.

### Epochs and promises

Each primary of a group owns one **epoch**. `CLUSTER PROMOTE` asks every voter at once for a new, higher epoch. A voter promises an epoch of a group to **at most one node**, writes the promise to `votes.state` in its cluster directory before it answers, and never takes it back. A node needs a majority of promises, and two majorities always share a voter, so **two nodes cannot both win an epoch**.

The request also names the epoch the candidate last saw. A voter that already promised a newer epoch to another node refuses (`PROMISED <epoch> <node>`): of several promotions started from the same view, at most one wins, even when they reach the voters in different orders. The loser gets an error listing each voter's answer and stays a replica. A promotion that failed leaves its promises behind; running `CLUSTER PROMOTE` again (here or on another replica) asks for a higher epoch and supersedes it. A retry of the same attempt asks for the same epoch, which voters grant again.

### Write leases

A primary accepts a write only while it holds a **write lease**: a majority of voters confirmed, within the last `MINIREDIS_CLUSTER_LEASE` ms, that it still owns its epoch. It asks each voter every quarter lease.

**The commit point.** A write commits at one moment: inside the storage engine, **under the engine's lock, before anything changes**, the engine asks the cluster whether this node still owns writes (a valid lease at its current epoch, not fenced, not stepping down). That is the same lock under which the write changes the data and is appended to the replication log and the AOF, so:

- a write that is refused there changes nothing at all (not even the removal of an expired key), is not journaled and not replicated; the client gets `CLUSTERDOWN Writes are refused on this primary: …`;
- a write that passes it is applied, journaled and replicated as one step, and is acknowledged (subject to `min_replicas` and the AOF policy as usual). A stall *after* the commit point (before the reply is sent) cannot undo it: the write happened while the lease was valid, so it is ordered before any successor's first write (see the timing argument below);
- every writing command goes through it: `SET`, `DELETE`, `MSET`, `INCR`/`DECR`, `EXPIRE`, `PERSIST`, `CLEAR`/`FLUSHDB`, and keys imported by a slot migration (`MIGRATEDATA`). Evictions caused by an allowed write are part of that write.
- Changes that are *not* new writes bypass it on purpose: a replica applying its primary's log, a full synchronisation, persistence recovery, the source deleting slots it no longer owns after a committed migration, and expiry removing keys whose time has passed (each node does that on its own clock; replicas also receive the primary's deletions).

Requests that waited for the engine's lock while the lease ran out are refused when they get it (tested with a writer blocked on the lock while ownership is lost, and with ownership lost during concurrent writers: every acknowledged write is journaled and nothing changes after the loss).

A voter that confirmed a lease keeps it for **1.5 leases**, from the moment it received the request. Until then it refuses to vote for another node of that group (`LEASED`: the primary was alive moments ago); `FORCE` turns that refusal into a promise with a wait. Once a voter has promised a newer epoch, it refuses to renew the old one (`SUPERSEDED`). So a replaced primary loses its lease at the latest 1 lease after its last majority confirmation, and its successor starts only after every voter it needed has let that lease expire. The two never overlap, even when the old primary never hears about the new one (it is partitioned, or frozen).

When writes stop, the primary says why:

```
CLUSTERDOWN Writes are refused on this primary: its write lease ended: epoch 1 of this group was promised to node 88888888 (it steps down when it hears from that node; if that node never took over, CLUSTER PROMOTE on this node reclaims the lease).
```

### Failures

| Situation | What happens |
|---|---|
| Two `CLUSTER PROMOTE` at the same moment (same or different replicas) | At most one wins (promises and the epoch basis). On one node, a second request while one runs is refused (`A promotion is already running on this node`). Tested: two replicas raced 6 times per run, with `FORCE`, while the primary was alive. |
| A request or reply is lost | The voter's promise is on disk; the candidate counts only replies it received. A retry asks for the same epoch and gets it again. Voter calls time out after half a lease (at most the bus request timeout), so a frozen voter does not hold an election up. |
| Primary partitioned or frozen | It cannot renew at a majority and stops accepting writes within one lease. A promotion elsewhere waits for its lease to end (with `FORCE`; without, it is refused until the lease ended). When it is reachable again it refuses writes and steps down. Tested by suspending the whole process (`NtSuspendProcess` / `SIGSTOP`), including a write sent to it while frozen. |
| Candidate crashes after winning, before taking over | The voters promised the new epoch, so the old primary loses its lease and **no node accepts writes**. Recover with `CLUSTER PROMOTE` on the old primary (it **reclaims** the lease at a higher epoch, keeping its data and replicas) or on a replica. The first attempt reports the unfinished promotion; the second supersedes it. The crashed node restarts as the replica it still was. Tested. |
| The old primary restarts after it was replaced | It comes back as a primary at its old epoch, fenced, with no lease. Its restart fence stays while any reachable member reports its group at a newer epoch (the successor, or a replica already following it). Otherwise writes wait for a quorum of fresh lease confirmations, which the voters that promised the newer epoch refuse (`SUPERSEDED`). It steps down when it hears from its successor. Both paths are tested with the successor frozen during the restart: with only another group's node reachable (the fence lifts, every write is refused by the lease) and with a replica of the successor reachable (the fence stays). |
| Slot migrations and a stale primary | `CLUSTER SETUP`, `MIGRATE` and `REBALANCE` need the write lease, and so does a migration target, for each step (`MIGRATEPREPARE`, the data, and the check the source commits on). Imported keys pass the target's commit point like any write, so a target that lost its lease mid-import refuses the batch and stores none of it. A source checks its own lease again right before it commits. The `SETUP` and target-side refusals are tested on a primary whose lease was superseded. |
| A voter restarts | Its promises come back from `votes.state`; the leases it confirmed do not, so it refuses to vote for 1.5 leases after start-up (`RESTARTED`), even with `FORCE`. A primary keeps its lease with the other voters meanwhile. Tested. |
| A voter's `votes.state` is damaged, or missing although the node has voted | The node refuses to start (a voter must never forget a promise). Tested: deleted, then overwritten with garbage, then restored from a copy. A voter that never voted (first start) creates an empty one. |
| Fewer than a majority of voters reachable | No promotion is possible and no primary can renew its lease, so **writes stop** within one lease, and reads go on. This is the price of never having two writable primaries. Tested by suspending two of three voters: every write is refused (none acknowledged, none stored) until they resume. |
| A lease reply is delayed | It counts from when the request was **sent**, never from when the reply arrived, so a late reply can only shorten the lease (unit-tested). |
| The race loser's own vote | A voter that promised an epoch to its own node, which then lost, accepts the winner's lease for that epoch (two nodes cannot both win it), so the winner keeps a full majority. |

### Assumptions and what is not guaranteed

- **Clock rates.** Leases measure durations with each node's monotonic clock (`LeaseClock`: see the next point); the clocks need not agree on the time, but they must run at about the same rate. A primary trusts a confirmation for 1 lease from when it *sent* the request; a voter keeps it for 1.5 leases from when it *received* it, and a candidate waits what the voter reports, from when the answer *arrived*. Message delays therefore only lengthen the margin; the 50% margin is all there is for rate differences (a primary's clock may run up to about 1.5 times slower than the voters' before the guarantee breaks; ordinary quartz drift is a few parts per million).
- **Suspended hosts and paused virtual machines.** A monotonic clock that stops while real time goes on is the extreme case of a slow clock. Leases therefore use a clock that keeps counting while the machine sleeps: `CLOCK_BOOTTIME` on Linux and `QueryInterruptTimePrecise` on Windows (the start-up log names the one in use, e.g. `lease clock: CLOCK_BOOTTIME`); other systems fall back to `steady_clock`, which may stop during a suspend. This covers sleep and hibernation of the host. It does **not** cover a virtual machine that the hypervisor pauses, snapshots and restores, or live-migrates: inside the guest, every clock may stop or be stepped in ways the guest cannot see. A primary in such a VM may find its lease still valid by its own clock after a long pause, while a successor elected meanwhile also writes. Do not run coordinated primaries in VMs that are paused or migrated without first stopping MiniRedis. A stopped *process* (not the host) is safe, because the clock keeps running (tested by suspending the process).
- **Durable voter directories.** A voter that loses `votes.state` (a wiped or restored-from-old-backup disk) may promise an epoch twice. A voter whose `votes.state` is **missing** while its `node.state` says it has voted with this voter list refuses to start, and a damaged one is refused too (both tested); restoring an older copy of the whole cluster directory cannot be detected. Remove such a voter from the voter list on every node instead of restoring it.
- **Process stalls.** A stall *before* the commit point (in the network, the parser, or waiting for the engine's lock) is harmless: the write is refused if the lease ran out meanwhile. A stall *inside* the commit itself (between the ownership check and the end of the change, both under the engine lock, a few microseconds normally) longer than the margin between the primary's lease (1 lease from when it sent the renewal) and the voters' hold (1.5 leases from when they received it) would let a write land after a successor's election; no test can show that this window is empty, only that it is short. The default lease is 3 s, so the margin is at least 1.5 s.
- **Reads** are not leased: a replaced primary serves reads until it steps down.
- **Data loss** on failover is unchanged: asynchronous replication, `ACCEPT-DATA-LOSS`, and `min_replicas` work as described above.
- **Changing the voter list is an offline operation.** Two voter lists must never be active at the same time: voters with the old list and voters with the new list each refuse the other's requests (`MISMATCH`), so each set can form its own majority. During a rolling restart from `{1,2,3}` to `{1,2,3,4,5}`, for example, a candidate with the new list could be elected by 3, 4 and 5 while the old primary renews its lease with 1 and 2. **Stop every voter that runs the old list before any voter starts with the new one** (other nodes may follow; until they restart, their requests are refused and they cannot write). After such a restart every lease starts from nothing and each decision needs a majority of the new list, so at most one node gets a lease. Two nodes may then believe they own the *same* epoch (when the new majority does not overlap the old one); only one of them can get a lease, but the other stays a primary that refuses writes until it is restarted as a replica. There is no online reconfiguration (joint consensus) for voters.
- Leader election stays manual: voters only decide between promotions an administrator started.

### Without voters

A cluster without `MINIREDIS_CLUSTER_VOTERS` keeps the earlier behaviour, but `CLUSTER PROMOTE` refuses unless you add `UNCOORDINATED`:

```
Error: This cluster has no voters (MINIREDIS_CLUSTER_VOTERS), so nothing would stop two replicas from being promoted at the same time, or a replaced primary from accepting writes. ...
```

`UNCOORDINATED` means you coordinate by hand: make sure the old primary is stopped and that nobody promotes another replica of the group at the same time. Two uncoordinated promotions at once can produce two primaries at the same epoch, and neither steps down. Primaries without voters need no lease.

## Restarts

| Event | What happens |
|---|---|
| Replica stopped cleanly (Ctrl+C) | It records its history and offset at shutdown and resumes incrementally if the primary's backlog still has the records (`partial resynchronisation`). |
| Replica crashed | It cannot know which records reached its persistence, so it discards its position and synchronises fully. |
| Primary stopped cleanly and restarted | Its data comes from its own persistence. It keeps its history and offset, but its in-memory backlog is empty: replicas that were fully caught up continue incrementally, the others synchronise fully. It stays fenced until a majority of the cluster is reachable. |
| Primary crashed and restarted | It starts a new history (it cannot vouch for the old offsets), so its replicas synchronise fully. Fenced as above. |
| Primary restarted after a failover | It steps down and becomes a replica of the new primary. |

## Inspecting replication

`CLUSTER REPLICATION` answers, on a primary: `role`, `epoch`, `repl_id`, `repl_offset`, `fenced`, `backlog_first_offset`, `backlog_bytes`, `min_replicas`, `connected_replicas` (online), `known_replicas`, one `replicaN:` line per replica (`id`, `address`, `acked` offset, `lag` in records, `last_seen_ms`, `state` online or offline), the coordination fields, `full_syncs` and `partial_syncs` (synchronisations it served). On a replica: `role`, `epoch`, `repl_id`, `repl_offset` (applied), `primary`, `primary_id`, `link` (`connecting`, `full-sync`, `loading`, `streaming`, `error` or `stopped`), `synced`, `primary_offset`, `lag_records`, `lag_ms`, `sync_progress` (during a full synchronisation only), `last_error` (when there is one), the coordination fields, `full_syncs` and `partial_syncs`. The coordination fields are `coordination:none`, or `coordination:voters` with `voters`, `quorum`, `voter`, `lease_ms`, and on a primary `write_lease`, `lease_ms_left` and `lease_confirmed_by`.

The same data is in `GET /api/cluster`, on the GUI's Cluster page, and in the metrics `miniredis_replication_offset`, `miniredis_replication_lag_records`, `miniredis_replication_connected_replicas`, `miniredis_replication_syncs_total{kind}`, `miniredis_replication_ack_timeouts_total`, `miniredis_promotion_votes_total{outcome}` and `miniredis_write_lease_losses_total`.

## Example: a primary with two replicas

```powershell
# Primary
$env:MINIREDIS_CLUSTER = "on"; $env:MINIREDIS_CLUSTER_SECRET = "change-me-to-a-long-random-secret"
$env:MINIREDIS_DATA_DIR = "data-p"; $env:MINIREDIS_PERSISTENCE = "on"
$env:MINIREDIS_TCP_PORT = "6380"; $env:MINIREDIS_RESP_PORT = "6381"; $env:MINIREDIS_CLUSTER_PORT = "16381"
.\build-release\MiniRedisTcpServer.exe
```

```powershell
# Replica 1 (replica 2: data-r2, ports 6580/6581/16581)
$env:MINIREDIS_CLUSTER = "on"; $env:MINIREDIS_CLUSTER_SECRET = "change-me-to-a-long-random-secret"
$env:MINIREDIS_DATA_DIR = "data-r1"; $env:MINIREDIS_PERSISTENCE = "on"
$env:MINIREDIS_TCP_PORT = "6480"; $env:MINIREDIS_RESP_PORT = "6481"; $env:MINIREDIS_CLUSTER_PORT = "16481"
$env:MINIREDIS_CLUSTER_PEERS = "127.0.0.1:16381"
$env:MINIREDIS_CLUSTER_ROLE = "replica"; $env:MINIREDIS_REPLICA_OF = "127.0.0.1:16381"
.\build-release\MiniRedisTcpServer.exe
```

Then, with `MiniRedisClient 127.0.0.1 6381` (the primary):

```text
> SET user:1 Alice
OK
> CLUSTER REPLICATION
role:primary
epoch:0
repl_id:04ff2062eaa5d6862e571c28bbe8a8526cfaa77c
repl_offset:1
fenced:0
backlog_first_offset:1
backlog_bytes:57
min_replicas:0
connected_replicas:2
known_replicas:2
replica0:id=500667143efd5a847c72e08094ee1b40edfc0758,address=127.0.0.1:16481,acked=1,lag=0,last_seen_ms=187,state=online
replica1:id=9ddaf5462cff84ea53a961b5f536cf518ffebcf8,address=127.0.0.1:16581,acked=1,lag=0,last_seen_ms=187,state=online
full_syncs:2
partial_syncs:0
```

On a replica (`MiniRedisClient 127.0.0.1 6481`):

```text
> GET user:1
Alice
> SET user:1 Bob
Error: READONLY You can't write against a replica; its primary is 127.0.0.1:16381 (cluster bus).
> CLUSTER REPLICATION
role:replica
epoch:0
repl_id:04ff2062eaa5d6862e571c28bbe8a8526cfaa77c
repl_offset:1
primary:127.0.0.1:16381
primary_id:08277271f455a8c439df330f9dac13c95cb516f0
link:streaming
synced:1
primary_offset:1
lag_records:0
lag_ms:229
full_syncs:1
partial_syncs:0
```

(Output of a live run on the ports above; ids and `repl_id` are random per cluster.)

To require one acknowledgement per write, start the primary with `MINIREDIS_MIN_REPLICAS=1`.

## Limitations

- Asynchronous by default; acknowledgements mean *applied*, not *fsynced*, on the replica.
- Manual failover only. Voters agree on who owns a group, under the assumptions in [Coordinated promotion](#coordinated-promotion); there is no replicated log agreed by consensus, and without voters there is no coordination at all.
- The backlog lives in memory only.
- A full synchronisation stores a snapshot file on the primary and a copy on the replica, so a replica needs about twice its data size in free disk space while synchronising.
- Clock skew between nodes shifts expiry on replicas (expiry times are absolute).
- A replica with its own memory limit (`MINIREDIS_MAX_MEMORY`) evicts keys on its own, and its data then differs from the primary's. Give replicas at least the primary's memory limit.
- Replicas cannot be chained: a replica replicates from a primary, not from another replica.
