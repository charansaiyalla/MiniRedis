# Metrics

MiniRedis counts what it does and how long it takes, and serves the figures in two forms:

- **`GET /metrics`**: the Prometheus text format, for a Prometheus server or anything else that reads it.
- **`GET /api/metrics`**: JSON with latency summaries (average, minimum, maximum, P50, P95, P99), for the web GUI and scripts.

Both are served by `MiniRedisServer`, the HTTP server. `MiniRedisTcpServer` collects the same figures but has no HTTP endpoint to serve them. The CLI collects nothing it can show.

Contents:

1. [Endpoints and access](#1-endpoints-and-access)
2. [Metric reference](#2-metric-reference)
3. [Latency histograms and percentiles](#3-latency-histograms-and-percentiles)
4. [Design](#4-design)
5. [Cost](#5-cost)
6. [Configuration](#6-configuration)
7. [Scraping with Prometheus](#7-scraping-with-prometheus)
8. [Tests](#8-tests)
9. [Limitations](#9-limitations)

## 1. Endpoints and access

| Endpoint | Format | Authentication off | Authentication on |
|---|---|---|---|
| `GET /metrics` | Prometheus text, version 0.0.4 | open | a session with any role, **or**, if `MINIREDIS_METRICS_TOKEN` is set, `Authorization: Bearer <token>` (then the token is the only way in) |
| `GET /api/metrics` | JSON | open | a session with any role |

With metrics turned off (`MINIREDIS_METRICS=off`) both answer `404`.

The metrics hold no keys, no values and no user names: only counts, sizes and durations. They do reveal how busy the server is and how much it stores. When the server is reachable by others, turn authentication on or set a token ([security.md](security.md)).

### `/metrics`

```
$ curl -s http://127.0.0.1:8080/metrics
# HELP miniredis_command_duration_seconds Time to parse and execute a command in the service (excludes network I/O)
# TYPE miniredis_command_duration_seconds histogram
miniredis_command_duration_seconds_bucket{le="1e-06"} 0
miniredis_command_duration_seconds_bucket{le="2.5e-06"} 3
...
miniredis_command_duration_seconds_bucket{le="+Inf"} 4
miniredis_command_duration_seconds_sum 1.37e-05
miniredis_command_duration_seconds_count 4
# HELP miniredis_commands_total Commands executed
# TYPE miniredis_commands_total counter
miniredis_commands_total{command="get"} 1
miniredis_commands_total{command="set"} 2
...
```

Families are sorted by name. A token is checked in constant time. A missing or wrong token gets `401` with `WWW-Authenticate: Bearer`.

### `/api/metrics`

```json
{
  "timestampMs": 1766400000000,
  "commandLatency": {
    "count": 4, "sumSeconds": 1.37e-05,
    "avgMicros": 3.4, "minMicros": 1.9, "maxMicros": 6.1,
    "p50Micros": 2.5, "p95Micros": 5.6, "p99Micros": 6.0
  },
  "metrics": {
    "miniredis_keys": {
      "type": "gauge", "help": "Keys stored",
      "series": [ { "labels": {}, "value": 2 } ]
    },
    "miniredis_commands_total": {
      "type": "counter", "help": "Commands executed",
      "series": [ { "labels": { "command": "get" }, "value": 1 }, ... ]
    },
    "miniredis_http_request_duration_seconds": {
      "type": "histogram", "help": "...",
      "series": [ { "labels": {}, "histogram": { "count": 12, "avgMicros": 210.4, ... } } ]
    }
  }
}
```

`commandLatency` repeats the overall command histogram at the top level for convenience; it is `null` if metrics are off. Every histogram in `metrics` carries the same summary fields.

## 2. Metric reference

Counters only grow, until the process restarts. Gauges go up and down. Histograms are described in [section 3](#3-latency-histograms-and-percentiles).

### Commands

| Metric | Type | Labels | Meaning |
|---|---|---|---|
| `miniredis_commands_total` | counter | `command` | Commands executed, for each command of the command table. Every command has a series from the start, with value 0 until it is used. |
| `miniredis_command_errors_total` | counter | `command` | Commands that ran and returned an error (for example `INCR` on a value that is not a number, or a write refused by the memory limit or by a failed disk) |
| `miniredis_command_parse_errors_total` | counter | | Requests refused before execution: an unknown command or wrong arguments |
| `miniredis_command_duration_seconds` | histogram | | Time spent parsing and executing a command inside the service. Network I/O, queueing and login checks are not included. |

These count commands from every client: the line protocol, RESP and the HTTP console. `AUTH`, `WHOAMI` and the user commands are answered by the security layer before the service and are not counted here.

### Database

| Metric | Type | Meaning |
|---|---|---|
| `miniredis_keys` | gauge | Keys stored |
| `miniredis_expiring_keys` | gauge | Keys with a TTL |
| `miniredis_expired_keys_total` | counter | Keys removed because their TTL ran out |
| `miniredis_evicted_keys_total` | counter | Keys evicted to stay within the memory limit |
| `miniredis_memory_estimated_bytes` | gauge | The engine's memory estimate ([architecture.md](architecture.md)) |
| `miniredis_memory_limit_bytes` | gauge | The memory limit; 0 means no limit |
| `miniredis_process_memory_bytes` | gauge | Memory of the whole process as the operating system reports it (working set on Windows, resident set on Linux); 0 if unknown |
| `miniredis_uptime_seconds` | gauge | Seconds since the database was opened |

### Network and thread pool

Each TCP server adds these, labelled `server="line"` or `server="resp"`:

| Metric | Type | Meaning |
|---|---|---|
| `miniredis_connections_open` | gauge | Client connections open |
| `miniredis_connections_accepted_total` | counter | Connections accepted |
| `miniredis_connections_rejected_total` | counter | Connections refused at the connection limit |
| `miniredis_server_commands_total` | counter | Requests answered by that server, including `AUTH` and refused ones |
| `miniredis_network_received_bytes_total` | counter | Bytes read from client sockets |
| `miniredis_network_sent_bytes_total` | counter | Bytes written to client sockets |
| `miniredis_thread_pool_workers` | gauge | Worker threads of the server's pool |
| `miniredis_thread_pool_queued_tasks` | gauge | Batches waiting for a worker (backpressure: [reliability.md](reliability.md)) |

### HTTP and security

| Metric | Type | Labels | Meaning |
|---|---|---|---|
| `miniredis_http_requests_total` | counter | `code` (`1xx` … `5xx`) | HTTP responses, by status class |
| `miniredis_http_request_duration_seconds` | histogram | | From routing a request to finishing its response |
| `miniredis_http_rate_limited_total` | counter | | Requests refused by the per-client rate limit (`429`) |
| `miniredis_logins_total` | counter | `result` (`success`, `failure`, `throttled`) | Login attempts over TCP, RESP and HTTP. Only with authentication on. |
| `miniredis_http_sessions` | gauge | | Browser sessions open. Only with authentication on. |

### Persistence

Only with persistence on ([persistence.md](persistence.md)):

| Metric | Type | Meaning |
|---|---|---|
| `miniredis_persistence_healthy` | gauge | 1 while the append-only file accepts writes, 0 after a disk failure |
| `miniredis_aof_bytes_since_snapshot` | gauge | Append-only file growth since the last snapshot |
| `miniredis_aof_unsynced_records` | gauge | Records written but not yet synced to disk (at most one second's worth with `everysec`) |
| `miniredis_snapshots_total` | counter | Snapshots written |
| `miniredis_snapshot_failures_total` | counter | Snapshots that failed |
| `miniredis_last_snapshot_duration_seconds` | gauge | How long the last snapshot took |
| `miniredis_last_snapshot_bytes` | gauge | Size of the last snapshot |
| `miniredis_last_snapshot_timestamp_seconds` | gauge | Unix time of the last snapshot; 0 if none |
| `miniredis_recovered_keys` | gauge | Keys loaded at start-up |

### Cluster

Only with clustering on ([cluster.md](cluster.md)). Labels take a few fixed values only. No node ids, addresses or key names appear as labels, so the number of series does not grow with the cluster or the data.

| Metric | Type | Meaning |
|---|---|---|
| `miniredis_cluster_nodes{state}` | gauge | Other known nodes by state (`healthy`, `unhealthy`, `unreachable`, …) as this node sees them |
| `miniredis_cluster_epoch` | gauge | This node's configuration epoch |
| `miniredis_cluster_fenced` | gauge | 1 while this primary refuses writes |
| `miniredis_cluster_is_primary` | gauge | 1 on a primary, 0 on a replica |
| `miniredis_cluster_shard_map_version` | gauge | Version of the shard map in use |
| `miniredis_cluster_slots_owned` | gauge | Hash slots this node owns |
| `miniredis_cluster_forwarded_total` | counter | Commands forwarded to the owner of their slot |
| `miniredis_cluster_forward_failures_total` | counter | Forwarded commands whose owner could not be reached or did not answer |
| `miniredis_cluster_routing_errors_total{reason}` | counter | Commands refused by routing: `crossslot`, `stale_map`, `other` |
| `miniredis_cluster_heartbeats_total{outcome}` | counter | Heartbeat exchanges: `ok`, `failed` |
| `miniredis_cluster_bus_auth_failures_total` | counter | Bus connections that failed the handshake |
| `miniredis_cluster_bus_protocol_errors_total` | counter | Malformed bus messages |
| `miniredis_replication_offset` | gauge | Last offset written (primary) or applied (replica) |
| `miniredis_replication_lag_records` | gauge | A replica's distance from its primary |
| `miniredis_replication_connected_replicas` | gauge | Replicas streaming from this primary |
| `miniredis_replication_backlog_bytes` | gauge | Replication history kept in memory |
| `miniredis_replication_syncs_total{kind}` | counter | Synchronisations: `full`, `partial` |
| `miniredis_replication_promotions_total` | counter | Promotions of this node (failovers) |
| `miniredis_replication_demotions_total` | counter | Times this node stepped down to replica |
| `miniredis_replication_ack_timeouts_total` | counter | Writes not acknowledged by `min_replicas` replicas in time |
| `miniredis_migrations_total{outcome}` | counter | Slot migrations: `done`, `failed` |
| `miniredis_migration_keys_total` | counter | Keys copied by slot migrations |
| `miniredis_promotion_votes_total{outcome}` | counter | Promotion votes this node answered as a voter: `granted` or `refused` ([replication.md](replication.md#coordinated-promotion)) |
| `miniredis_write_lease_losses_total` | counter | Times a voter told this primary that a newer epoch of its group was promised to another node |

All values are atomics or are read under the cluster node's own lock when scraped.

## 3. Latency histograms and percentiles

A histogram counts each duration into one of **22 buckets** with upper bounds 1, 2.5 and 5 per decade from 1 µs to 10 s (1 µs, 2.5 µs, 5 µs, 10 µs, … 5 s, 10 s), plus a last bucket for anything longer. It also keeps the exact count, sum, minimum and maximum. Durations are recorded in nanoseconds. In the Prometheus output they are in seconds, as Prometheus expects.

The average, minimum and maximum are exact. **P50, P95 and P99 are estimates.** They are computed from the bucket counts by linear interpolation inside the bucket where the percentile falls, which is the same method as Prometheus's `histogram_quantile()`. They are then limited to the observed minimum and maximum. The estimate is always in the right bucket, so its error is at most the width of that bucket, which is at most 2.5 times its lower bound. For example, a P99 reported as 800 µs means the true P99 is between 500 µs and 1 ms. The tests check this on known data.

Both the endpoint and Prometheus see all observations since start-up, not a recent window. For "the last minute", let Prometheus compute rates (`rate(..._bucket[1m])`), or compare two readings. The GUI does the latter.

## 4. Design

The code is in `include/metrics/Metrics.hpp` and `src/metrics/Metrics.cpp`. It depends only on the standard library; no metrics library was added.

- **`MetricsRegistry`** holds metric families by name. `counter()`, `gauge()` and `histogram()` return the series for a name and a set of labels, creating it on first use. Asking again returns the same object, so the hot path keeps a pointer and never looks it up again. A name has one type: asking for it with another type throws. Names must be valid Prometheus names.
- **`Counter`, `Gauge` and `Histogram`** are updated with relaxed atomic operations and take no lock. Each is split into 8 cache-line-aligned shards, and each thread updates its own shard. Without this, eight threads timing commands into the same histogram spent 64 ns per update fighting over one cache line; with shards it is 3 ns ([measurements](benchmark_results/metrics.md)). Reading adds the shards up. A histogram's count is the sum of its buckets, so a reading taken during updates is still consistent, which Prometheus requires. Sum, minimum and maximum may be one update apart.
- **Function series** (`registry.function(type, name, help, labels, reader)`) are read when the metrics are collected, not updated on every change. The database, persistence, network and login figures work this way: the components already keep these numbers, and reading them on each scrape costs nothing between scrapes. `function()` returns a `Registration`, and the series exists as long as it does. Owners declare their registrations so they are destroyed before what they read: the service's registrations are its last member, and `MiniRedisServer` clears the TCP servers' registrations before it stops the servers. If a reader throws, its sample is left out and the rest of the scrape goes on.
- **`MiniRedisService`** owns the registry, because every protocol goes through it. It times `execute` (line protocol, HTTP console) and `executeArguments` (RESP), and counts commands in an array indexed by command type, so recording is an array access and a few atomic adds. `HttpServer` and the TCP servers add their series to the service's registry, so one scrape returns everything.
- **The HTTP request timer** starts in the pre-routing handler and stops in the server's logger callback, which runs after every response, including errors, refusals and `429`s. A thread-local start time connects the two, because cpp-httplib handles each request on one thread from start to end.
- **`setEnabled(false)`** turns off the per-command counters and the timing. The function series still answer, since they cost nothing until read. The endpoints answer `404` when metrics are off.

## 5. Cost

Measured with `miniredis_metrics_bench` (Release, Windows 11, 16 hardware threads; the full output is in [benchmark_results/metrics.md](benchmark_results/metrics.md)):

| | Metrics off | Metrics on | Difference |
|---|---:|---:|---:|
| 1 thread, commands through the service | 3.2–4.7 M/s | 2.7–3.8 M/s | **−16 to −20 %**, +49 to +60 ns per command |
| 8 threads, commands through the service | 1.5–1.8 M/s | 1.2–1.4 M/s | **−20 to −23 %**, +141 to +190 ns per command |

So the cost is **not negligible in isolation**. Most of the single-thread cost is the two clock reads per command: `steady_clock::now()` costs about 25 ns on this machine. Updating a counter and a histogram costs another 10–20 ns.

Seen from a client, the cost is small. One request over loopback takes 42–50 µs at the median ([RESP measurements](benchmark_results/resp_protocol.md)), so 50–190 ns is 0.1–0.4 % of a request. This end-to-end figure is inferred from the two measurements; it was not measured with metrics turned on and off over the network.

A scrape of the service's registry takes 25–30 µs to render (about 5 KB of text), and does not block commands.

If the cost matters, for example when MiniRedis is embedded and called in a tight loop, turn metrics off with `MINIREDIS_METRICS=off`.

## 6. Configuration

| Setting | Environment | Option | Default | Used by |
|---|---|---|---|---|
| `metrics.enabled` | `MINIREDIS_METRICS` | `--metrics` | `on` | both servers |
| `metrics.token` | `MINIREDIS_METRICS_TOKEN` | (none: secret) | none | HTTP server |

The token must be at least 16 characters, with no spaces. Like other secrets it is shown as `***` by `--print-config`, cannot be given on the command line, and is redacted from logs. See [configuration.md](configuration.md).

## 7. Scraping with Prometheus

```yaml
scrape_configs:
  - job_name: miniredis
    scrape_interval: 15s
    static_configs:
      - targets: ["miniredis.internal:8080"]
    authorization:
      type: Bearer
      credentials_file: /etc/prometheus/miniredis-token   # same value as MINIREDIS_METRICS_TOKEN
```

Useful queries:

```
rate(miniredis_commands_total[1m])                                    # commands per second, by command
histogram_quantile(0.99, rate(miniredis_command_duration_seconds_bucket[5m]))
miniredis_memory_estimated_bytes / miniredis_memory_limit_bytes      # how full (limit set)
increase(miniredis_logins_total{result="failure"}[10m])             # failed logins
miniredis_persistence_healthy == 0                                    # alert: disk failure
```

The rate limit (`http.rate_limit`, 50 per second per client by default) is far above what a scraper needs.

## 8. Tests

- **`Metrics`** (`tests/metrics/MetricsTest.cpp`, 7 tests): counters and gauges under 8 threads; histogram count, sum, minimum, maximum, buckets, boundaries ("less than or equal"), values above the last bucket and negative durations; percentile estimates inside the right bucket; snapshots during concurrent updates are self-consistent; registry rules (same object, one type per name, invalid names, function series that end with their registration, a failing reader); the exact Prometheus format, including label escaping, cumulative buckets and sorting; the service counting commands, errors and parse errors and stopping when disabled; the TCP server series (connections, commands, exact byte counts, workers) and their removal.
- **`HttpApi`**: `/metrics` and `/api/metrics` contents, and that no keys or values appear in them.
- **`HttpSecurity`**: with authentication on, both need a login; the bearer token opens `/metrics` only, and wrong or scheme-less tokens are refused.

## 9. Limitations

- Counters restart from zero with the process; that is normal for Prometheus, which handles resets with `rate()`.
- Per-command latency is not broken down by command. One histogram per command would multiply the scrape size by about 20; the per-command counters and the overall histogram cover the usual questions.
- Percentiles are bucket estimates (see [section 3](#3-latency-histograms-and-percentiles)), not exact values.
- `MiniRedisTcpServer` has no HTTP endpoint for its metrics.
- No push gateway, OpenTelemetry or StatsD export.
