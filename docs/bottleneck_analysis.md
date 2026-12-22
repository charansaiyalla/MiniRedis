# Bottleneck analysis (Phase 14, Step 14.8)

> Historical record of the Phase 14 engine (no TTL, LRU or lock). Steps 3–5 added per-operation bookkeeping and a mutex; their cost is measured in [benchmark_results/step3_5.md](benchmark_results/step3_5.md).

Each candidate below was identified by code review or by the baseline ([benchmark_results/baseline.md](benchmark_results/baseline.md)), and then checked against measured evidence. A candidate is only optimised if all of the following hold:
1. The evidence shows a real cost.
2. The fix is small and local.
3. The fix changes no behaviour and no public API.
4. The fix can be verified by the existing tests.

Anything that would change an API or observable behaviour is listed as a recommendation for the project owner, not applied.

Evidence notation: "allocs / bytes" are per operation from the counting `operator new`. They are deterministic and were identical in both baseline runs. Times are medians; differences below about 20% per row are within run-to-run noise.

## Summary

| # | Candidate | Evidence | Decision |
|---|---|---|---|
| 1 | Console I/O in the real executable | 5.2 µs per command, against 0.22 µs for parse + execute | **Option B applied after approval** (stream settings in `main.cpp`; prompt flush kept). See below. |
| 2 | `Parser` copies the SET value twice | `parser_set`, 4 KiB value: 5 allocs / 8,292 B, where one copy needs 3 / 4,178 | **Apply** (internal, no API change) |
| 3 | `CommandProcessor` GET copies the value a second time | `processor_get`, 4 KiB value: 2 allocs / 8,194 B, while `StorageEngine::get` alone needs 1 / 4,097 | **Apply** (internal, no API change) |
| 4 | Rehashing while the store grows | 35% of insert time at 1M entries, pauses of up to 317 ms | **Needs approval** (new API). Not recommended now. |
| 5 | `StorageEngine::get` returns a copy | 1 alloc + full value copy per `get` of a value over 15 bytes | Not changed: the copy is the API's contract |
| 6 | One `std::vector` allocation per parsed command | 1 alloc per command for short commands | Not changed: `Command` is a public type |
| 7 | `validate()` builds a name string on every command | 0 allocations (names fit SSO); processor GET 78 ns in total | Rejected: no measurable cost |
| 8 | `toUpper` builds a string for every command name | 0 allocations (names are at most 6 characters) | Rejected: no measurable cost |
| 9 | `clear()` cost, memory retained after delete/clear | 113 ns per entry at 1M; footprint follows the peak | Rejected: inherent to `std::unordered_map` and the C runtime heap |
| 10 | Node-based hash table (cache misses at large N) | 6–10× slower per operation at 1M entries than at 1k | Out of scope: it would need a different container design |

## 1. Console I/O in the real executable (needs approval)

**Evidence.**
- 200,001 piped commands take 1.04 [1.02] s in the real executable, i.e. 5.2 µs per command.
- The same commands through parse + execute take 0.22 µs each, and through `CLI::run` over string streams 0.35–0.38 µs.
- More than 90% of the real program's time is therefore spent in console stream I/O.

**Cause.** Two library defaults, together with an explicit flush:
- `std::cin` and `std::cout` are synchronised with C stdio (`std::ios::sync_with_stdio(true)`). With libstdc++, that makes every stream operation go through the C library character by character, without a C++-side buffer.
- `CLI::run` writes `kPrompt << std::flush` before reading every line, so each command ends with at least one write system call.

**Experiment (scratch builds only, production code untouched).** Same input file (100,000 SET + 100,000 GET + EXIT), Release `-O3`, 5 timed runs after 1 warm-up, wall time in ms. Each variant's output was compared with `cmp` and was byte-identical to the unmodified program's.

| Variant | Run times (ms) | Approx. vs as-is |
|---|---|---:|
| As-is | 868, 852, 875, 869, 893 (second session: 1118, 994, 983, 1010, 1032) | — |
| Prompt flush removed, streams still synced | 909, 904, 900, 910, 903 | no gain |
| `sync_with_stdio(false)` + `cin.tie(nullptr)` in `main`, flush **kept** | 711, 753, 715, 737, 789 | ≈ 15–30% faster |
| `sync_with_stdio(false)` + `cin.tie(nullptr)`, flush removed | 145, 158, 142, 143, 155 | ≈ 6× faster |

The as-is timing moved by about 15% between two sessions minutes apart, which is consistent with the noise level in the baseline. The 6× result is far outside that noise; the 15–30% result is only just outside it.

**Alternatives.**
- **A. Leave as is.** Simplest and fully interactive. It is fast enough for a human at a terminal: 5 µs per command is invisible to a person.
- **B. (Recommended if any change is wanted.)** Add `std::ios::sync_with_stdio(false);` and `std::cin.tie(nullptr);` at the start of `main()`, and keep the explicit prompt flush.
  - Output is byte-identical, and the prompt still appears before the program waits for input. This was checked with input arriving slowly through a pipe.
  - Gain: roughly 15–30% for piped input.
  - Risk: none for the current code, which does not mix C stdio and C++ streams. Code added later must not use `printf`/`puts` on the same streams.
  - The change is in `main.cpp` only; the CLI and its tests are untouched.
- **C.** Option B, plus flushing the prompt only when no input is already waiting (for example, checking `in_avail()` before flushing).
  - About 6× faster for piped or scripted input.
  - It changes a behaviour that the Phase 13 CLI tests explicitly verify (the prompt is flushed before every read, as `FlushRecordingBuf` checks). On some platforms `in_avail()` is not a reliable "input pending" signal.
  - Not recommended without a real need for scripted bulk loading.

**Decision: the project owner approved option B, and it has been applied.** `main()` now calls `std::ios::sync_with_stdio(false)` and `std::cin.tie(nullptr)` before any stream I/O. The CLI, including its explicit prompt flush, is unchanged. Option C was not implemented.

Verification: all 15 CTest entries pass in Debug and strict Release, with 0 warnings. Seven smoke scenarios (SET/GET, HELP, EXIT, EOF without a trailing newline, CRLF input, empty input, errors) produce byte-identical stdout, empty stderr and the same exit codes as the previous executables. With input arriving slowly through a pipe, the prompt is visible before each read, as before. For the measured effect, see [comparison.md](benchmark_results/comparison.md#5-console-io-option-b).

## 2. Parser copies the SET value twice (applied)

**Evidence.**
- `parser_set` with a 4,096-byte value: 5 allocations and 8,292 requested bytes per command (715 [696] ns).
- That is exactly two copies of the key (17 B) and two copies of the value (4,097 B), plus the vector (64 B): 2 × 17 + 2 × 4,097 + 64 = 8,292.

**Cause.**
- `parseSet` returns `Command{spec.type, {std::string(key), std::string(value)}}`.
- The braced list creates an `std::initializer_list<std::string>`, whose elements are `const`. The vector must therefore copy them; it cannot move them.
- Each argument string is built once as a temporary and then copied into the vector.

**Fix.** Build the vector explicitly: `reserve(2)`, then `emplace_back(key)` and `emplace_back(value)` directly from the `string_view`s, then move the vector into the `Command`. Each string is constructed once, in place.

**Expected result.** For values longer than 15 bytes: 3 allocations and about 4,178 bytes, so the copy work halves. For short keys and values, the two avoided copies are inline (SSO) copies of 32-byte objects, worth a few nanoseconds at most. That is below the measurement noise, and no gain is claimed for short commands.

**Behaviour.** Unchanged: same `Command` value, same errors. Verified by the 34 parser tests and the end-to-end tests.

## 3. CommandProcessor GET copies the value a second time (applied)

**Evidence.**
- `processor_get` with 4,096-byte values: 2 allocations and 8,194 requested bytes per command (596 [546] ns).
- `StorageEngine::get` alone needs 1 allocation and 4,097 bytes (`get_hit` large_value).

**Cause.**
- `if (const auto value = storage_.get(args[0])) { return success(*value); }`.
- Because `value` is `const`, `*value` is a const lvalue, and `success(std::string message)` must copy it, instead of taking over the string that `get` already allocated.

**Fix.** Declare `auto value = storage_.get(args[0]);` (not const) and pass `std::move(*value)`. The string returned by the storage engine becomes the result message without a second copy.

**Expected result.** For values longer than 15 bytes: 1 allocation per GET instead of 2, and half the bytes copied. Short values: no change (0 allocations before and after).

**Behaviour.** Unchanged: `value` is a local that is not used after the move. Verified by the 27 processor tests and the end-to-end tests.

## 4. Rehashing while the store grows (needs approval; not recommended now)

**Evidence.**
- Inserting 1M entries into the mirror map: 554 [516] ns per insert without `reserve`, 354 [333] ns with it, about 35% faster in both runs.
- Worst batch: 317 ms without `reserve`, 2.6 ms with it.
- 17 rehashes occur on the way to 1M entries.

**Options.**
- Add `StorageEngine::reserve(std::size_t)`. That is a public API addition, which the Phase 14 rules require approval for.
- Construct the internal map with a fixed initial bucket count. That changes memory use for every store, including empty ones.

**Why not recommended now.** No code path in MiniRedis knows the final size in advance. The CLI inserts one key per command. With no caller that could pass a meaningful size, a `reserve` API would only be speculative, and the amortised cost of growing (about 200 ns per insert at 1M) is small next to the 5 µs I/O cost per command. Revisit this if a bulk-load or persistence feature (out of scope for Phase 14) is added.

## 5–10. Rejected candidates

- **5. `get` returns a copy.** `std::optional<std::string>` is the documented contract of `StorageEngine::get`. Returning a reference, pointer or `string_view` would avoid the copy, but it would change the public API and introduce lifetime hazards: a pointer into the map is invalidated by a later `remove`, `clear` or rehash. The copy is cheap for short values (no allocation, thanks to SSO). Not changed.
- **6. One vector allocation per parsed command.** `Command::arguments` is a `std::vector<std::string>` in a public header, used by the processor and by tests. Replacing it with a fixed-size array or small-vector would be an API change, to save one small allocation (32–64 bytes) per command. That is about 20 ns, against a 5 µs I/O cost. Not changed.
- **7. `validate()` name string.** All command names are at most 6 characters, so `std::string name(...)` stays inside the string object (SSO), with 0 allocations. That is confirmed by `processor_get` short at 0 allocs/op. The whole processor GET, including validation, costs 78 ns. Making the construction lazy would save at most a few nanoseconds and would complicate the code. Rejected.
- **8. `toUpper` in the parser.** Same reasoning: command names fit SSO (0 allocations; parser GET's only allocation is the arguments vector). Rejected.
- **9. `clear()` cost and memory retention.** Freeing N nodes is inherent to a node-based container. The C runtime heap keeping freed memory, and libstdc++ keeping the bucket array after `clear()`, are standard-library behaviour. Shrinking the bucket array on `clear()` (by swapping with a new map) would release about 11 MiB at 1M entries, but would make the next fill rehash 17 times again. There is no evidence that either matters for MiniRedis's use. Rejected.
- **10. Cache misses at large N.** These come from `std::unordered_map`'s design: one heap node per entry, reached through a pointer. An open-addressing table could be 2–3× faster at large sizes, but it is a redesign, would need new code or a new dependency, and is outside the scope of an optimisation pass. Rejected.

## What Step 14.9 changes

Only candidates 2 and 3. Both are internal to a `.cpp` file, change no header, and remove a redundant copy that the allocation counters show exactly. Their expected effect is limited to commands whose key or value is longer than 15 bytes. Candidates 1 and 4 were presented to the project owner as decisions. Option B of candidate 1 was approved and applied afterwards. Candidate 4 is not applied.
