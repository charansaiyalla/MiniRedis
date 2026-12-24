# Troubleshooting

Problems by symptom, with the likely cause and what to do. Start-up problems are reported all at once, each naming the setting and where it came from; `--print-config` shows every value and its source ([configuration.md](configuration.md)).

## Building

| Symptom | Cause and fix |
|---|---|
| `sodium.h: No such file or directory` | libsodium is missing: `pacman -S mingw-w64-x86_64-libsodium` (MSYS2) or `apt install libsodium-dev`. |
| A built program exits at once without output on Windows | The GCC runtime DLLs are not on `PATH`: add `C:\msys64\mingw64\bin`. |
| Linking `MiniRedisServer.exe` fails with "Permission denied" | The server is still running from that build directory. Stop it and build again. |

## Starting a server

| Message | Cause and fix |
|---|---|
| `port conflict: the … server (…) and the … server (…) would both listen on port …` | Two listeners share a port (client ports, HTTP, cluster bus). Give each its own. |
| `MINIREDIS_CLUSTER_SECRET: … at least 16 characters` | Clustering needs a shared secret of 16 or more characters on every node. |
| `MINIREDIS_REPLICA_OF … required` | A replica needs its primary's **cluster bus** address (not its client port). |
| `MINIREDIS_NODE_ID … differs from the id stored in …` | The data directory belongs to another node. Use a new directory for a new node. |
| `append-only file … is corrupt (…)` | A snapshot or AOF record failed its checksum somewhere other than a torn final write; the server refuses to start rather than lose data silently. See [persistence.md](persistence.md). |
| warning: `the cluster bus listens on … (not loopback)` | Bus traffic is authenticated but not encrypted: keep that network private. |
| `votes.state is missing from …` | This node is a voter that has voted with this voter list (its `node.state` says so), but its promises are gone. Starting would let it promise an epoch twice. Restore the file from the same directory's backup only if it is the latest; otherwise remove this node from `MINIREDIS_CLUSTER_VOTERS` on every node (offline, see [replication.md](replication.md#assumptions-and-what-is-not-guaranteed)). |
| `votes.state does not start with MRVOTES 1` (or another `votes.state` error) | The voter's promise file is damaged. Same fix as above. |

## Clients

| Error | Meaning and fix |
|---|---|
| `NOAUTH` / `WRONGPASS` / `NOPERM` | Authentication is on: log in (`AUTH user password`, or the GUI login), or use a role that may run the command ([security.md](security.md)). |
| `Server busy: connection limit reached` | `MINIREDIS_TCP_MAX_CONNECTIONS` reached. Close idle clients or raise the limit. |
| `… write needs an estimated … bytes, more than the memory limit of … bytes` | `MINIREDIS_MAX_MEMORY` is too small for the value, even after eviction. |

## Cluster

| Error or symptom | Meaning and fix |
|---|---|
| Start fails with `MINIREDIS_CLUSTER_PEERS lists this node's own address` | The peer list contains this node's own bus address, usually because every node got the same list. Give each node a list of the other nodes only (as `deploy/docker-compose.cluster.yml` does). In a container with `restart: unless-stopped` this shows as a restart loop. |
| Nodes never see each other | Different `MINIREDIS_CLUSTER_SECRET` or `MINIREDIS_CLUSTER_NAME` (the log shows `handshake refused`), a `PEERS` entry pointing at a client port instead of the bus, or `MINIREDIS_CLUSTER_ADVERTISE` missing behind NAT or Docker. |
| A node is `unhealthy` / `unreachable` | No heartbeat for half or all of `MINIREDIS_CLUSTER_FAILURE_TIMEOUT`. It may be down, overloaded or cut off. This is a suspicion, not proof ([cluster.md](cluster.md#membership-and-failure-detection)). |
| `CLUSTERDOWN Writes are fenced on this primary: restarted …` | A restarted primary waits for a majority of the nodes it knows. Start the others, or check with `CLUSTER NODES` that no other primary of its group exists, then `CLUSTER UNFENCE`. |
| `CLUSTERDOWN Writes are refused on this primary: …` | Coordinated cluster: this primary has no valid write lease (a majority of voters has not confirmed it recently, or another node was promised a newer epoch). The write was **not** applied. The message says why; `CLUSTER REPLICATION` shows `write_lease` and `lease_confirmed_by`. Reach a majority of voters, or, if the reason names an unfinished promotion, run `CLUSTER PROMOTE` on this node to reclaim the lease. |
| `CLUSTERDOWN … minority partition` | This primary can reach only a minority. Restore the network. `CLUSTER UNFENCE` only if you are sure the other side has no primary for this group. |
| `CLUSTERDOWN The node that owns this key (…) is unreachable` | The slot's primary is down. Restart it, or promote its replica ([replication.md](replication.md#failover)). |
| `CLUSTERDOWN … may or may not have been executed` | The owner received the command but did not answer in time. Check the key before retrying a non-idempotent command (`INCR`, `DECR`). |
| `CLUSTERDOWN The shard map is in conflict` | Two maps with the same version differ. See [sharding.md](sharding.md#resolving-a-shard-map-conflict). |
| `CROSSSLOT` | The keys of an `MGET`/`MSET` belong to different primaries. Put related keys under one `{hash tag}`. |
| `TRYAGAIN … being migrated` | Writes to slots in a migration are paused until it is committed or aborted. Retry. |
| `READONLY` | A write sent to a replica. Send it to the primary (any node, in a sharded cluster with the primary up). |
| `REPLICALAG` | The replica is not in sync (`replica_reads=synced`). Read from the primary, wait, or use `replica_reads=any` if stale reads are acceptable. |
| `NOREPLICAS Not enough good replicas to write` | `min_replicas` cannot be met. Nothing was changed. |
| `NOREPLICAS The write was applied on the primary, but only …` | The write **is** applied on the primary but was not acknowledged by enough replicas in time ([replication.md](replication.md#acknowledgement-policy-min_replicas)). |
| A replica keeps doing full synchronisations | Its offset falls out of the primary's backlog: raise `MINIREDIS_REPL_BACKLOG`, or find out why it disconnects (`last_error` in `CLUSTER REPLICATION`). |
| A migration stays in `aborting` | The source cannot reach the target to tell it to discard its partial copy. Bring the target back. If it is gone for good, `CLUSTER FORGET` it, and the source gives up. |
| `CLUSTER SETUP` refused: keys would be stranded | A node holds keys that the new map would give to another node. Set up on empty nodes, or move the data first. |

## Web GUI

| Symptom | Fix |
|---|---|
| "Cannot reach the server" | `MiniRedisServer` is not running, or `VITE_API_BASE_URL` points elsewhere ([web_gui.md](web_gui.md)). |
| Requests blocked by CORS | Add the GUI's origin to `MINIREDIS_ALLOWED_ORIGINS`. |
| `421 Host not allowed` | The server listens on loopback and the browser addressed it by another name. Use `localhost` or `127.0.0.1` in `VITE_API_BASE_URL`, or add the GUI's origin to `MINIREDIS_ALLOWED_ORIGINS`. |
| Cluster page says "Clustering is off" | The `MiniRedisServer` the GUI talks to runs without `MINIREDIS_CLUSTER=on`. |

## Docker

| Symptom | Fix |
|---|---|
| `docker compose up` stops with `MINIREDIS_CLUSTER_SECRET must be set` | Create `.env` from `deploy/.env.example` with your own secrets ([deployment.md](deployment.md#docker-compose-cluster)). |
| Nodes restart in a loop | `docker compose logs <node>`. Usually a setting error, reported at start-up. |
