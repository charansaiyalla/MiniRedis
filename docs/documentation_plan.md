# Documentation plan (Phase 15)

This plan records the documentation audit carried out at the start of Phase 15 (repository at commit `a138d8f`). It also sets out the documentation structure that follows from it.

## 1. Inventory of existing documentation

| File | Content | Assessment |
|---|---|---|
| `README.md` | Overview, goals, "Planned Features", technologies, repository tree, build commands, performance summary, status | Partly outdated: implemented commands are listed under "Planned Features" next to TTL/LRU/persistence. There is no architecture, command or testing information, and no example session. |
| `docs/performance_metrics.md` | Phase 14 metric definitions and measurement constraints | Accurate, detailed. Keep. |
| `docs/benchmark_plan.md` | Phase 14 benchmark methodology and harness specification | Accurate, detailed. Keep. |
| `docs/benchmark_results/baseline.md` | Raw baseline results and A/A noise | Historical record. Keep unchanged. |
| `docs/benchmark_results/comparison.md` | Before/after results, including console I/O option B | Accurate. Keep. |
| `docs/performance_analysis.md` | Interpretation of the baseline | Accurate as a baseline analysis. Its executable figure (5.2 µs per command) predates the I/O change and needs a cross-reference to the current figure. |
| `docs/bottleneck_analysis.md` | Candidates, evidence, decisions | Accurate. Keep. |
| Code comments in headers | Contracts of every public class and method | Accurate. They are the source for the module documentation. |
| `CMakeLists.txt`, `benchmarks/CMakeLists.txt` comments | Build and benchmark notes | Accurate. |
| `tests/e2e/RunScenario.cmake` header comment | How the E2E runner works | Accurate. |

There was no document describing the architecture, the modules, the command syntax, the build procedure, the test suite, the design decisions or the limitations.

## 2. Gaps and issues found

**Missing documentation**
- Architecture and the command flow through CLI → Parser → CommandProcessor → StorageEngine.
- Module-level reference: classes, method signatures, error handling.
- Command reference with exact syntax, output strings and parsing rules.
- Build guide, including the benchmark option and Windows runtime DLL requirements.
- Testing guide: test inventory, counts, how to run individual tests.
- Design decisions and their trade-offs.
- Limitations and future scope.
- Repository structure explanation.

**Outdated or misleading content**
- README "Planned Features" mixes the eight implemented commands with features that do not exist (TTL, LRU, persistence, logging).
- README "Technologies" lists "GoogleTest (Later)". GoogleTest is not used: the tests are standalone executables. This is planned, not current.
- `docs/performance_analysis.md` §7 quotes 5.2 µs per command for the real executable. That was correct at the baseline, but it is about 3 µs since the console I/O change.

**Implementation details worth documenting (found during the audit, not changed)**
- `CLI`'s constructor takes `miniredis::parser::Parser&` (non-const) but stores and uses it as `const Parser&`. `Parser::parse` is `const`, so a const reference would be enough. This is a harmless inconsistency in the public signature. It is recorded here rather than changed, because Phase 15 does not modify public APIs.
- `GET` prints `(nil)` both for a missing key and for a key whose stored value is the literal text `(nil)`. The two cases cannot be told apart from the CLI output alone; `EXISTS` can tell them apart.
- Through the CLI, keys cannot contain whitespace (they are whitespace-delimited tokens), and values cannot contain line breaks. `StorageEngine` itself accepts any non-empty key.

## 3. Documentation structure

| Document | Audience and purpose |
|---|---|
| `README.md` | Entry point: what MiniRedis is, quick start, an example session, links. Short. |
| `docs/project_overview.md` | What the project is, why it exists, how it relates to Redis, scope |
| `docs/architecture.md` | Layers, responsibilities, command flow, diagrams, design principles |
| `docs/modules.md` | Per-module reference: files, namespaces, types, methods, errors |
| `docs/commands.md` | User-facing command reference with exact outputs |
| `docs/build_and_installation.md` | Prerequisites, configure/build/run, CMake options, troubleshooting |
| `docs/testing.md` | Test strategy, inventory, counts, how to run, instrumented checks |
| `docs/performance.md` | Summary of Phase 14, linking to the detailed reports |
| `docs/design_decisions.md` | Decisions, reasons, benefits, limitations |
| `docs/limitations_and_future_scope.md` | What is not supported now; possible future work |
| `docs/project_structure.md` | Repository tree and the purpose of each directory |
| Existing Phase 14 documents | Detailed performance methodology and evidence (unchanged, plus a cross-reference) |

**README versus detailed documents.** The README keeps only what a new developer needs in the first five minutes: purpose, status, features, commands at a glance, one architecture diagram, build/run/test/benchmark commands, an example session, and short highlights with links. Exact error strings, parsing rules, method signatures, test inventories and benchmark detail live only in `docs/`. This avoids duplicates going out of date.

## 4. Verification approach

- Every class name, namespace, signature and file path is taken from the headers and sources at `a138d8f`.
- Every output string in `docs/commands.md` is taken from the source (`kHelpText`, `kPrompt`, the error builders) and checked against the E2E `.expected` files. The example session was produced by running the current executable.
- Build commands are checked against `CMakeLists.txt` and re-run.
- Test counts are taken from running the test executables.
- Performance figures are copied only from `docs/benchmark_results/` and the Phase 14 analysis documents.
- Final checks: relative links resolved by script, Mermaid blocks reviewed against the code, Debug and strict Release builds with all 15 CTest entries, benchmark target build, executable smoke test, and a `git diff` showing documentation-only changes.
