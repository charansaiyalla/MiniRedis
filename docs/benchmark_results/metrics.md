# Metrics overhead measurements

Release build, GCC 16.2 (MinGW-w64), Windows 11, 16 hardware threads.
Program: `benchmarks/MetricsBenchmark.cpp`.

```
cmake --build build-release --target miniredis_metrics_bench
build-release/benchmarks/miniredis_metrics_bench [operations-per-thread]
```

The benchmark runs commands straight through `MiniRedisService` with no
network, so the difference is not hidden behind socket time. Rounds alternate
metrics off and on on the same database (5 each, after a warm-up), and the
median of each is reported. "Per command" is the extra wall time per command
for the whole process: `1/on - 1/off`.

## Last run (400,000 commands per thread, 3 GET : 1 SET on 1,000 keys)

```
== Primitives (1 thread, 20000000 operations each)
  steady_clock::now()     23.7 ns
  Counter::inc()           6.5 ns
  Histogram::observe()    13.3 ns
  Histogram::observe(), 8 threads on one histogram: 3.5 ns per observation (wall time / total)

== Commands through MiniRedisService (3 GET : 1 SET, 400000 per thread, median of 5)
  threads       metrics off       metrics on       change    per command
  1             4262043 op/s      3398092 op/s       -20.3%       +59.7 ns
  8             1837351 op/s      1407172 op/s       -23.4%      +166.4 ns

== Collection (service registry: 12 families, 10,000 keys)
  collect()                7.5 us
  renderPrometheus()      23.5 us  (5128 bytes)
```

## All runs of the final code

| Run | 1 thread: change | 1 thread: per command | 8 threads: change | 8 threads: per command |
|---|---:|---:|---:|---:|
| 1 | −16.5 % | +53.3 ns | −22.4 % | +186.7 ns |
| 2 | −18.6 % | +49.1 ns | −20.0 % | +141.2 ns |
| 3 | −16.0 % | +59.6 ns | −22.5 % | +189.8 ns |
| 4 | −20.3 % | +59.7 ns | −23.4 % | +166.4 ns |

Absolute rates vary by about ±20 % between runs on this laptop because of
frequency scaling. The relative cost is steadier.

## Before sharding

The first version used one atomic per counter and one set of atomics per
histogram:

```
  Counter::inc()           4.0 ns
  Histogram::observe()    13.6 ns
  Histogram::observe(), 8 threads on one histogram: 63.5 ns per observation
  1 thread:  -13.1 %, +43.5 ns per command
  8 threads: -18.6 %, +144.6 ns per command
  renderPrometheus()     102.0 us
```

Splitting each metric into 8 cache-line-aligned shards, one per thread,
reduced contended histogram updates from 63.5 ns to 3.5 ns. The cost per
command with 8 threads did not improve measurably: it stays within the
run-to-run spread. So contention on the metric itself was not the main cost.
An uncontended counter update went from 4.0 to 6.5 ns, because it now has to
find the thread's shard. The sharded version was kept because it keeps update
cost flat as threads are added; with one shared line it would grow with every
core.

## What it means

- **In isolation the cost is not negligible**: 16–20 % of in-process
  throughput with one thread, 20–23 % with eight. A command through the
  service costs only about 250–300 ns, so any fixed addition is a large
  fraction of it.
- **Where it goes**: two `steady_clock::now()` calls make up about 48 ns.
  Counter and histogram updates add about 20 ns. With eight threads the extra
  time per command is larger than the sum of the parts. This was not broken
  down further; a likely reason is the longer time between engine lock
  acquisitions while threads contend for the lock.
- **Seen from a client** the cost is 0.1–0.4 % of a request. Loopback requests
  take 42–50 µs at the median ([resp_protocol.md](resp_protocol.md)). This is
  inferred from the two measurements, not measured end to end with metrics on
  and off.
- **Collection** of the service's registry takes about 8 µs and rendering
  about 25 µs. Scrapes do not block commands.
- `MINIREDIS_METRICS=off` removes the per-command cost.
