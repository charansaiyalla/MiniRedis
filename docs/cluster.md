# Cluster

MiniRedis servers (`MiniRedisTcpServer` and `MiniRedisServer`) can form a cluster: nodes find each other, watch each other with heartbeats, replicate data from primaries to replicas ([replication.md](replication.md)) and split the key space into hash slots owned by different primaries ([sharding.md](sharding.md)). This page covers the foundation: nodes, identity, the cluster bus, membership, failure detection, fencing, administration and examples.

**Status: experimental.** The cluster is tested with real multi-process clusters (see [testing.md](testing.md)), but it is an educational implementation. It has **no consensus protocol** (no Raft or Paxos): failure detection is suspicion-based, failover is manual, and the cluster bus is authenticated but **not encrypted**. Do not treat it as a production-grade distributed database. What it does guarantee is stated precisely on this page and in [replication.md](replication.md#consistency-guarantees).

- [Concepts](#concepts)
- [Configuration](#configuration)
- [The cluster bus](#the-cluster-bus)
- [Membership and failure detection](#membership-and-failure-detection)
- [Fencing](#fencing)
- [CLUSTER commands](#cluster-commands)
- [HTTP API, GUI and metrics](#http-api-gui-and-metrics)
- [Examples](#examples)
- [Limitations](#limitations)

## Concepts

| Term | Meaning |
|---|---|
| **Node** | One server process with clustering on. It keeps serving its normal client ports (line protocol, RESP, HTTP) and also listens on the cluster bus. |
| **Node id** | 40 hex digits, generated at the first start and kept in `node.state` in the cluster directory. A node keeps its identity across restarts and address changes; a new identity needs a new directory. |
| **Cluster name** | Shared by every node (`MINIREDIS_CLUSTER_NAME`). A node of another cluster is refused even with the right secret. |
| **Cluster bus** | A separate TCP port for traffic between nodes only (heartbeats, replication, forwarded commands, migrations). |
| **Member** | Another node this node has heard from. Members are never removed automatically; `CLUSTER FORGET` removes one. |
| **Epoch** | A counter raised by each promotion. A higher epoch wins when two primaries of the same replication group meet. |
| **Replication group** | A primary and its replicas. Identified by the id of the group's first primary, so it survives failovers. |
| **Shard map** | Which primary owns each of the 16384 hash slots. Versioned, persisted, and the same on every node. |

### Node states

Each node holds its own view of every member's state. The transitions are explicit and anything else is refused (and counted in the log):

```
Starting -> Joining | Leaving | Stopped     (every node joins before it is healthy)
Joining  -> Healthy | Unhealthy | Unreachable | Leaving | Stopped
Healthy  -> Unhealthy | Unreachable | Leaving | Stopped
Unhealthy -> Healthy | Unreachable | Leaving | Stopped
Unreachable -> Joining | Healthy | Leaving | Stopped
Leaving  -> Stopped
Stopped  -> Joining                          (it came back)
```

- **Healthy**: heard from within half the failure timeout.
- **Unhealthy**: silent for more than half the failure timeout (suspected).
- **Unreachable**: silent for the whole failure timeout (suspected down).
- **Leaving / Stopped**: the node announced a clean shutdown.

## Configuration

Clustering is off by default. These settings apply to both server programs; like every setting they can come from the environment, the command line or the configuration file ([configuration.md](configuration.md)).

| Variable | Default | Meaning |
|---|---|---|
| `MINIREDIS_CLUSTER` | `off` | `on` to join a cluster |
| `MINIREDIS_CLUSTER_NAME` | `miniredis` | Name shared by every node |
| `MINIREDIS_CLUSTER_SECRET` | (none) | Shared secret, at least 16 characters; **required**. Never logged or shown (`***`). |
| `MINIREDIS_CLUSTER_HOST` | `127.0.0.1` | Address the cluster bus listens on |
| `MINIREDIS_CLUSTER_PORT` | `16381` | Cluster bus port (`0`: any free port, for tests) |
| `MINIREDIS_CLUSTER_ADVERTISE` | host:port above | Address other nodes dial (behind NAT, in containers) |
| `MINIREDIS_CLUSTER_PEERS` | (none) | Comma-separated bus addresses to contact at start-up. One reachable member is enough: the others are learned from it. It must not contain the node's own bus address (the node refuses to start), so nodes sharing a configuration each need their own list. |
| `MINIREDIS_CLUSTER_DIR` | `<data_dir>/cluster` | Node id, epoch, known nodes, shard map and migration state |
| `MINIREDIS_NODE_ID` | generated | Fixed id (40 hex digits); must match the stored one |
| `MINIREDIS_CLUSTER_HEARTBEAT` | `1000` | Milliseconds between heartbeats to each member |
| `MINIREDIS_CLUSTER_FAILURE_TIMEOUT` | `5000` | Milliseconds of silence before a member is unreachable (at least two heartbeats) |
| `MINIREDIS_CLUSTER_CONNECT_TIMEOUT` | `2000` | Bus connection timeout |
| `MINIREDIS_CLUSTER_REQUEST_TIMEOUT` | `5000` | Bus reply timeout |

Replication settings (`MINIREDIS_CLUSTER_ROLE`, `MINIREDIS_REPLICA_OF`, `MINIREDIS_MIN_REPLICAS`, …) are in [replication.md](replication.md#configuration).

Start-up validation refuses a missing or short secret, a replica without a primary, a heartbeat that does not fit twice into the failure timeout, port conflicts with the client ports, and an unwritable cluster directory. It **warns** when the bus listens on a non-loopback address, because bus traffic is not encrypted.

## The cluster bus

Internal traffic never shares a port with clients. The bus is a second `TcpServer` (the same event loop and bounded thread pool as the client servers) with its own limits: 16 workers, 512 connections, 64 MiB maximum message.

**Format.** Bus messages are RESP arrays, `MRCLUSTER <version> <TYPE> <fields…>`. The format version is `1`. A message with another version, an unknown type or the wrong number of fields is refused with a `PROTOCOL` error and counted (`miniredis_cluster_bus_protocol_errors_total`). Values are binary-safe.

**Authentication.** Every connection starts with a mutual challenge-response over the shared secret, using HMAC-SHA-256 from libsodium:

1. The client sends `HELLO` with its node id, cluster name and a random nonce.
2. The server answers with its own id, its own nonce, and an HMAC over both nonces and both ids proving it knows the secret.
3. The client checks that proof, then sends `AUTH` with its own HMAC.

The secret itself never crosses the network. A wrong secret, a wrong cluster name, or any other message before `AUTH` is refused and the connection is closed (`miniredis_cluster_bus_auth_failures_total`). A client also checks that the node it reached has the id it expected, which catches a stale address that now belongs to another node.

**No encryption.** The handshake proves identity, but messages after it travel in clear text and are not integrity-protected against an active attacker on the path. Keep the bus on a private network (the Docker Compose file puts it on an internal network: [deployment.md](deployment.md#docker-compose-cluster)). See [security.md](security.md#cluster-bus).

**Promotion messages.** `VOTE group epoch based-on force voter-set-hash` asks a voter to promise an epoch of a group to the sender (the authenticated peer, never a field), and `LEASE group epoch voter-set-hash` asks it to confirm the sender's write lease. Each voter keeps its promises in `votes.state` (`MRVOTES 1`, then one `group epoch node` line per group) in its cluster directory, written before it answers ([replication.md](replication.md#coordinated-promotion)).

**Timeouts and reconnects.** Every bus call has a connect and a reply timeout. Links to members reconnect with backoff. A call that times out after it was sent is reported as *unknown outcome* and is never retried automatically (see [sharding.md](sharding.md#routing)).

## Membership and failure detection

Each node keeps one heartbeat link per member. A heartbeat carries the sender's full description: state, role, epoch, group, replication offset, shard map version and hash, client addresses. The reply lists the members the receiver knows, so a node that knows one seed learns the whole cluster (simple gossip).

**Failure detection is suspicion-based.** A member is *unhealthy* after more than half the failure timeout without a successful heartbeat, and *unreachable* after the whole timeout. This is a local opinion, not a fact: a slow network, a paused process or a partition look the same as a crash, and two nodes can disagree. Nothing irreversible happens automatically because of a suspicion:

- members are never removed automatically;
- **failover is never automatic**: an administrator promotes a replica ([replication.md](replication.md#failover));
- keys owned by an unreachable primary are refused with `CLUSTERDOWN` rather than served from somewhere else.

A node that comes back on another address is recognised by its id. Its address is updated, and it does not count as a new node.

`CLUSTER FORGET <id>` removes a member from this node's list, and from its count of cluster nodes. For 60 seconds the node ignores that member's heartbeats so that gossip does not bring it straight back. Run it on every node, after the forgotten node has been shut down for good.

## Fencing

A primary refuses writes (`CLUSTERDOWN … fenced`) while it might not be the only primary of its group:

| Reason | When it ends |
|---|---|
| **restarted**: a primary restarts knowing other members | when a majority of the known nodes is reachable and none of them is a newer primary of its group |
| **minority partition**: with 3 or more known nodes, a primary can reach only a minority | when a majority is reachable again |
| **replaced**: a member of its group is a primary with a higher epoch | never: the node steps down to a replica of the new primary and resynchronises |

The majority is counted over node ids: the members this node has heard from, plus the ones remembered in `node.state`, plus itself. The remembered list is saved whenever a new node or a new address is learned, so it survives a crash.

`CLUSTER UNFENCE` (admin) lifts a fence by hand, for example after you have checked that the other side of a partition is really gone. Fencing reduces the window for two primaries; it does not make it impossible. Without consensus a fenced-off node cannot know for certain what the other side did.

## CLUSTER commands

`CLUSTER` is one command with subcommands. It is available on every protocol (CLI, line protocol, RESP, HTTP `POST /api/command`). The read-only subcommands need *read* access, and the administrative ones need the *admin* role when authentication is on. Without clustering, `CLUSTER INFO` answers `cluster_enabled:0` and the other subcommands report that clustering is off.

| Subcommand | Access | Answer |
|---|---|---|
| `CLUSTER HELP` | read | the subcommands |
| `CLUSTER INFO` | read | `cluster_state`, node counts by state, slots assigned, shard map version and conflict flag, this node's id, state, role, epoch, fence flag, bus address, failure-detection settings, and one `problem:` line per problem |
| `CLUSTER NODES` | read | one line per node: id, bus address, client address (`host:resp-port`), role, state, `epoch=`, `primary=` (short id or `-`), `offset=` (replication offset), `flags=` (`myself`, `fenced`, `synced`), `slots=` (ranges it owns) and `heard=` (ms since its last heartbeat) |
| `CLUSTER HEALTH` | read | `ok`, `degraded` or `fail`, then the reasons |
| `CLUSTER MYID` | read | this node's id |
| `CLUSTER REPLICATION` | read | see [replication.md](replication.md#inspecting-replication) |
| `CLUSTER SHARDS` / `KEYSLOT key` / `ROUTING key` / `MIGRATIONS` | read | see [sharding.md](sharding.md) |
| `CLUSTER SETUP` / `MIGRATE ranges id` / `REBALANCE` | admin | see [sharding.md](sharding.md) |
| `CLUSTER PROMOTE [FORCE] [ACCEPT-DATA-LOSS] [UNCOORDINATED]` | admin | promote this replica, or reclaim this primary's write lease; see [replication.md](replication.md#failover) and [coordinated promotion](replication.md#coordinated-promotion) |
| `CLUSTER UNFENCE` | admin | lift a write fence |
| `CLUSTER FORGET id` | admin | remove a member |

`CLUSTER HEALTH` is `fail` when this node is leaving or stopped, the shard map is in conflict, some hash slots have no owner, or a slot owner is unreachable (its keys are unavailable). It is `degraded` when a member is suspected or unreachable, this node's writes are fenced, this replica is not in sync, or a migration is running.

New error codes are sent without the `ERR` prefix over RESP, like Redis: `CLUSTERDOWN`, `CROSSSLOT`, `TRYAGAIN`, `READONLY`, `NOREPLICAS`, `REPLICALAG` and `STALEMAP` (see [protocol.md](protocol.md#error-codes)).

## HTTP API, GUI and metrics

- `GET /api/cluster` (read access) returns this node's whole view as JSON: members, replication, shard map, migrations and counters, or `{"enabled": false}`. See [api.md](api.md#get-apicluster).
- `GET /api/health` has a `cluster` component (`ok`, `degraded` or `down`, the same rules as `CLUSTER HEALTH`).
- The GUI's **Cluster** page shows the overview, nodes, replication, hash slots and migrations, and gives administrators buttons for SETUP, MIGRATE, REBALANCE, PROMOTE, UNFENCE and FORGET. Each button runs the same `CLUSTER` command and shows its real answer. See [web_gui.md](web_gui.md#cluster).
- Prometheus metrics: `miniredis_cluster_*`, `miniredis_replication_*`, `miniredis_migration*`. See [metrics.md](metrics.md#cluster).

## Examples

All examples use `MiniRedisTcpServer` from a Windows build directory; on Linux drop `.exe` and use `export VAR=value`. Every node needs its own data directory and ports. The secret below is an example: generate your own (`openssl rand -hex 24`).

### Single node (no cluster)

```powershell
$env:MINIREDIS_PERSISTENCE = "on"
.\build-release\MiniRedisTcpServer.exe
```

Nothing changes for a single node: clustering is off unless `MINIREDIS_CLUSTER=on`.

### A three-node cluster

```powershell
# Terminal 1 (node A, the seed)
$env:MINIREDIS_CLUSTER = "on"; $env:MINIREDIS_CLUSTER_SECRET = "change-me-to-a-long-random-secret"
$env:MINIREDIS_DATA_DIR = "data-a"; $env:MINIREDIS_PERSISTENCE = "on"
$env:MINIREDIS_TCP_PORT = "6380"; $env:MINIREDIS_RESP_PORT = "6381"; $env:MINIREDIS_CLUSTER_PORT = "16381"
.\build-release\MiniRedisTcpServer.exe
```

```powershell
# Terminal 2 (node B): same secret, its own directory and ports, A as seed
$env:MINIREDIS_CLUSTER = "on"; $env:MINIREDIS_CLUSTER_SECRET = "change-me-to-a-long-random-secret"
$env:MINIREDIS_DATA_DIR = "data-b"; $env:MINIREDIS_PERSISTENCE = "on"
$env:MINIREDIS_TCP_PORT = "6480"; $env:MINIREDIS_RESP_PORT = "6481"; $env:MINIREDIS_CLUSTER_PORT = "16481"
$env:MINIREDIS_CLUSTER_PEERS = "127.0.0.1:16381"
.\build-release\MiniRedisTcpServer.exe
```

Node C is the same with `data-c`, ports `6580`/`6581`/`16581` and the same peers. Each node prints its id and bus address at start-up, for example `Cluster 'miniredis': node 7a21870d…, bus 127.0.0.1:16481`.

### Inspecting cluster health

```powershell
.\build-release\MiniRedisClient.exe 127.0.0.1 6381
```

```text
> CLUSTER INFO
cluster_enabled:1
cluster_name:miniredis
cluster_state:ok
cluster_known_nodes:3
cluster_healthy_nodes:3
cluster_suspected_nodes:0
cluster_unreachable_nodes:0
cluster_slots_assigned:0
cluster_shard_map_version:0
cluster_shard_map_conflict:0
my_id:c8fd534e96a885bae9efa2dac46d3ee56d592b33
my_state:healthy
my_role:primary
my_epoch:0
my_fenced:0
my_bus:127.0.0.1:16381
failure_detection:suspicion (heartbeat 1000 ms, timeout 5000 ms)
> CLUSTER NODES
c8fd534e96a885bae9efa2dac46d3ee56d592b33 127.0.0.1:16381 127.0.0.1:6381 primary healthy epoch=0 primary=- offset=0 flags=myself slots=- heard=now
14b6581e496a004c8369468e446c30c7e73013ff 127.0.0.1:16581 127.0.0.1:6581 primary healthy epoch=0 primary=- offset=0 flags=- slots=- heard=913ms
823fccf418c04fd82c0a03ef238f47cd2e3bf24c 127.0.0.1:16481 127.0.0.1:6481 primary healthy epoch=0 primary=- offset=0 flags=- slots=- heard=291ms
> CLUSTER HEALTH
ok
```

(A live run before `CLUSTER SETUP`, so no slots are assigned yet: see [sharding.md](sharding.md#example-a-three-node-sharded-cluster).)

Or open the GUI's Cluster page, or `curl http://127.0.0.1:8080/api/cluster` on a `MiniRedisServer` node.

### Starting and stopping nodes

- **Stop** a node with Ctrl+C (or `SIGTERM`, `docker stop`). It announces `Leaving`, stops its client servers and the bus, writes its final snapshot, and records a clean shutdown. A replica then resumes from its position when it restarts ([replication.md](replication.md#restarts)).
- **Kill** (crash): the others mark it *unhealthy*, then *unreachable*. Its keys are refused with `CLUSTERDOWN` until it comes back.
- **Start** it again with the same data directory: it keeps its id, rejoins through its remembered peers (or `MINIREDIS_CLUSTER_PEERS`), reloads its data, and serves its slots again. A restarted primary stays fenced until a majority of the nodes is reachable.

### Recovering a failed node

1. Look at `CLUSTER HEALTH` and `CLUSTER NODES` on a surviving node to see which node failed and what is unavailable.
2. If the machine and its data directory survive, **restart the node** with the same directory. It rejoins and serves its data again. A replica resynchronises: partially after a clean stop, fully after a crash.
3. If it was a **primary and it will not come back soon**, promote one of its replicas (`CLUSTER PROMOTE` on the replica, with `FORCE` only if the old primary is still reachable from somewhere but you are sure clients cannot use it). If it refuses because the replica is behind, promote the replica it names; use `ACCEPT-DATA-LOSS` only when losing the reported writes is acceptable. See [replication.md](replication.md#failover).
4. If the node is **gone for good** and it was a replica, or a primary whose slots you have moved or whose replica you promoted, run `CLUSTER FORGET <id>` on every remaining node.
5. A replacement node gets a **new** data directory (and so a new id) and joins like any new node.

## Limitations

- No general consensus: failure detection is local suspicion and failover is manual. Only group ownership is decided by a majority, and only when voters are configured ([replication.md](replication.md#coordinated-promotion)); without them, fencing narrows but does not close the window for two primaries.
- The cluster bus is authenticated (HMAC-SHA-256) but not encrypted.
- At most 64 nodes in a cluster (`kMaxMembers`); a node refuses members beyond that.
- Membership is gossip over heartbeats, which is O(n²) in messages. That is fine for tens of nodes, not thousands.
- Clocks: TTLs travel as absolute wall-clock times. Clock skew between nodes shifts when a replicated or migrated key expires.
