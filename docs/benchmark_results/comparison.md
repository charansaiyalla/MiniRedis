# Before/after comparison (Phase 14, Step 14.10)

This file compares the baseline ([baseline.md](baseline.md)) with the code after the two optimisations applied in Step 14.9 ([bottleneck_analysis.md](../bottleneck_analysis.md), candidates 2 and 3):

1. **Parser:** `SET` arguments are built with `reserve(2)` + `emplace_back` instead of from a braced initializer list, so the key and value are constructed once instead of copied twice.
2. **CommandProcessor:** the value returned by `StorageEngine::get` is moved into the GET result instead of being copied a second time.

No public header changed. The storage engine, the CLI and all observable output are unchanged. All 125 tests pass (Debug and strict Release, 0 warnings). Sections 1–4 cover these two optimisations. The later, separately approved console I/O change in `main.cpp` (option B) is measured on its own in [section 5](#5-console-io-option-b).

## Method

Three kinds of evidence were collected. They are listed in order of reliability.

1. **Allocation counts** from the full benchmark suite, before and after. These are exact and deterministic: identical between the two baseline runs in every row.
2. **Interleaved A/B timing.** The saved baseline binary and the new binary ran the `layers`, `profiles`, `basic` and `patterns` sections alternately:
   - 4 rounds with the baseline binary first in each pair, then 4 rounds with the new binary first.
   - Each section run uses the plan's 1 warm-up + 7 measured repetitions.
   - Interleaving spreads slow drift in machine state (temperature, turbo, background load) over both binaries. Reversing the order exposes any first/second position bias.
   - For each row: the median of the 4 per-round medians per binary, and in how many rounds the new binary was faster.
3. **Two full runs of the whole suite after the change** (same command as the baseline). **The second full run was disturbed**: from section D onwards, every row was 1.5–3.7× slower than in the first run, including code that did not change (`mirror_insert`, `get_random`). This is an external disturbance on the laptop, not a code effect. The full after-runs are therefore used only for allocation counts and the executable timing, and not for per-row timing claims.

**Control.** Most rows of the A/B comparison run code that did not change at all: every `StorageEngine` benchmark in `basic`, `profiles` and `patterns`. Those rows show how large an apparent change can be between two builds of identical code. That is the bar a real effect must clear.

## 1. Allocations: the deterministic result

Every row of the full suite was compared; exactly two rows changed, both as predicted in the bottleneck analysis:

| Benchmark | Before: allocs / bytes per op | After: allocs / bytes per op | Change |
|---|---:|---:|---:|
| `parser_set`, 10,000 commands, 4 KiB values | 5 / 8,292 B | 3 / 4,178 B | −40% allocations, −49.6% bytes |
| `processor_get`, 10,000 commands, 4 KiB values | 2 / 8,194 B | 1 / 4,097 B | −50% allocations, −50% bytes |
| All other 113 rows (short commands, storage operations, workloads, memory) | — | identical | 0% |

For short keys and values (≤ 15 bytes), the removed copies were small-string (inline) copies that never allocated, so allocation counts for short commands are unchanged (parser: 1 per command, the arguments vector; processor GET: 0).

## 2. Timing of the targeted operations (interleaved A/B)

Median ns per command (median over 4 rounds). "Faster in" counts rounds in which the new binary was faster.

| Benchmark | Order | Before | After | Change | Faster in |
|---|---|---:|---:|---:|---|
| `parser_set`, 4 KiB values | baseline first | 665.9 | 487.9 | **−26.7%** | 4 of 4 |
| `parser_set`, 4 KiB values | new first | 747.5 | 523.8 | **−29.9%** | 4 of 4 |
| `processor_get`, 4 KiB values | baseline first | 544.5 | 404.6 | **−25.7%** | 4 of 4 |
| `processor_get`, 4 KiB values | new first | 544.6 | 419.2 | **−23.0%** | 4 of 4 |
| `parser_set`, short | baseline first | 134.9 | 120.6 | −10.7% | 3 of 4 |
| `parser_set`, short | new first | 134.6 | 123.1 | −8.5% | 4 of 4 |
| `processor_get`, short | baseline first | 80.4 | 76.6 | −4.8% | 2 of 4 |
| `processor_get`, short | new first | 77.9 | 92.2 | +18.4% | 1 of 4 |
| parse + execute, short SET/GET | baseline first | — | — | −5.6% | 3 of 4 |
| parse + execute, short SET/GET | new first | — | — | +2.9% | 0 of 4 |
| `CLI::run` over string streams | baseline first | — | — | −4.5% | 4 of 4 |
| `CLI::run` over string streams | new first | — | — | +7.1% | 1 of 4 |

**Test against the control.** Across all 103 rows, a row was counted as "changed" if it moved by at least 20% in the same direction in both orders, with the new binary faster (or slower) in all 4 rounds of each order. **Only two rows qualify: the two large-value rows above.** None of the 95 rows that run unchanged storage code meets this criterion, although many of them move by 10–50% in one order or the other. This is why a single comparison, or even one order of interleaving, would not have been sufficient evidence.

## 3. What did not change (or could not be shown to change)

- **Short commands (≤ 15-byte keys and values):** no reliable change.
  - `parser_set` short is 8–11% faster in both orders. That is in the expected direction, but within the size of the bias that unchanged code shows (the `basic` section of unchanged storage code reads 9–11% *faster* in the new binary in both orders, and `profiles` reads +10% / −2%).
  - `processor_get` short, parse + execute and `CLI::run` change sign with the order.
  - The expected gain for short commands is a few nanoseconds (two inline 32-byte copies) and is below what this setup can resolve. **No speed-up is claimed for short commands.**
- **Storage operations, workloads, memory and hash-table behaviour:** the code did not change, and allocations are identical. The timing differences seen there (up to ±50% in individual rows) are measurement artifacts: run order, machine state, and the different code layout of a relinked binary.
- **The real executable** (200,001 piped short commands):

| Run | Wall time (median of 5) |
|---|---:|
| Baseline run 1 | 1.042 s |
| Baseline run 2 | 1.020 s |
| After run 1 | 0.947 s |
| After run 2 (disturbed run) | 1.095 s |

  The spread between runs (0.95–1.10 s) is larger than any effect the change could have on short commands, and the program is dominated by console I/O (≈ 5 µs per command; [bottleneck_analysis.md](../bottleneck_analysis.md), candidate 1). **No change in end-to-end performance is claimed.**

## 4. Conclusion

| Claim | Evidence | Status |
|---|---|---|
| Parsing a `SET` with a value longer than 15 bytes makes 2 fewer allocations and copies the key and value once instead of twice | Exact allocation counts | **Verified** |
| `GET` of a value longer than 15 bytes through the processor makes 1 allocation instead of 2 and copies the value once instead of twice | Exact allocation counts | **Verified** |
| With 4 KiB values, parsing `SET` is ≈ 27–30% faster and processor `GET` ≈ 23–26% faster on this machine | 8 of 8 interleaved rounds in both orders; only rows to pass the control criterion | **Supported** (one machine, one compiler) |
| Short commands, storage operations or the real executable got faster | Within run-to-run and build-to-build noise | **Not claimed** |

The two optimisations remove redundant work that scales with value size. They don't change MiniRedis's overall performance profile. That profile is set by console I/O for the real program, and by the memory hierarchy for large stores. Both are documented in [bottleneck_analysis.md](../bottleneck_analysis.md) as decisions for the project owner. Console I/O was then addressed by option B (section 5).

## 5. Console I/O: option B

Applied after the project owner approved it, as a separate step after sections 1–4. `main()` now calls `std::ios::sync_with_stdio(false)` and `std::cin.tie(nullptr)` before any I/O. The CLI and its explicit prompt flush are unchanged; option C (conditional flushing) was not implemented.

**Method.** This is section G of the benchmark (the real executable):
- Input: 100,000 SET + 100,000 GET + EXIT (200,001 commands), redirected from a file, with stdout redirected to a file.
- Each measurement is 1 warm-up plus 5 measured runs, wall time including process start; the median is reported.
- The executable from just before this change (with the section 1–4 optimisations) was compared with the new one. Both were driven by the same `miniredis_bench` binary, alternating, for 4 rounds with the old executable first and 4 rounds with the new one first.
- Every run passed the harness's correctness check: exit code 0, 100,000 `OK` responses, and the exit message.

| Round | Order | Old: median wall time | New: median wall time | Change |
|---:|---|---:|---:|---:|
| 1 | old first | 0.753 s | 0.550 s | −27.0% |
| 2 | old first | 0.787 s | 0.570 s | −27.6% |
| 3 | old first | 0.809 s | 0.600 s | −25.8% |
| 4 | old first | 0.842 s | 0.599 s | −28.9% |
| 5 | new first | 0.860 s | 0.599 s | −30.3% |
| 6 | new first | 0.874 s | 0.609 s | −30.3% |
| 7 | new first | 0.885 s | 0.624 s | −29.5% |
| 8 | new first | 0.889 s | 0.618 s | −30.5% |

- **The new executable was faster in 8 of 8 rounds, by 25.8–30.5%.** Median over rounds: 0.85 s → 0.60 s, or about 4.2 µs → 3.0 µs per command.
- Both variants drifted slower over the session (by about 15%). That drift is why the comparison is paired per round rather than made across the session.
- The size of the effect agrees with the earlier scratch experiment in [bottleneck_analysis.md](../bottleneck_analysis.md) (15–30%).
- This is one machine (Windows console streams, GCC 16.2 / libstdc++). The gain comes from libstdc++ no longer routing every character through C stdio, so the size of the effect depends on the platform and standard library.

**Behaviour.** For 7 smoke scenarios (SET/GET, HELP, EXIT, EOF without a trailing newline, CRLF input, empty input, error commands):
- stdout, stderr (empty) and exit codes are byte-identical between the old and new Debug and Release executables.
- The prompt is still visible before each read while the program waits for slow piped input.
- All 15 CTest entries (125 tests) pass in Debug and strict Release.

Console I/O remains the largest cost of the real program, at about 3 µs per command against about 0.22 µs for parse + execute. The rest of that cost is the per-prompt flush (one write per command), which option B deliberately keeps.

## Reproducing

```text
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --target miniredis_bench MiniRedis
build-release/benchmarks/miniredis_bench --exe build-release/MiniRedis.exe
```

For an A/B comparison, keep a copy of the baseline `miniredis_bench` executable. Run both binaries alternately per section (`--only layers`, `--only profiles`, …) for several rounds in both orders, and compare per-round medians. Compare against rows whose code did not change before believing any timing difference.
