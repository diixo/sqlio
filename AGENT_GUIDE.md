# Shared agent guidelines

These rules apply whether the repository is being changed with Claude Code, Codex, or by a person.

## Project sources of truth

- [`docs/SQLITE_CPP17_SDLC.md`](docs/SQLITE_CPP17_SDLC.md): the original specification.
- [`docs/requirements.md`](docs/requirements.md): requirement IDs (CON-, FR-, NFR-). Cite them in plans, tests, ADRs and pull requests.
- [`docs/architecture.md`](docs/architecture.md) and [`docs/adr/`](docs/adr/): module boundaries, invariants (INV-) and decisions.
- [`docs/roadmap.md`](docs/roadmap.md): backlog task IDs (M1-3, M2-4, ...) with acceptance evidence.
- [`docs/progress.md`](docs/progress.md): actual status, owner decisions, waivers, known limitations.

## Milestones and decisions

- Work only on tasks of the current milestone. A milestone starts after the previous gate passes in CI or the owner records a waiver in `docs/progress.md`.
- One backlog task is one pull request. Split a task that does not fit one reviewable change and update the roadmap.
- Record design decisions and deviations as ADRs (`docs/adr/0000-template.md`). Ask the owner before changing C++17, embedded deployment, the isolation target, compatibility policy, file format or release scope.
- Before persistence code (M3), the file format spec must be approved.

## Before changing code

- Read the relevant implementation, tests, documentation and ADRs first.
- Confirm the requested behavior and identify observable acceptance criteria, linked to requirement and task IDs.
- For multi-file or ambiguous work, make a short plan. Ask the user when a product or safety decision cannot be inferred.
- Preserve unrelated working-tree changes.

## While working

- Prefer the smallest complete change and reuse existing project patterns.
- Strict C++17: no C++20/23 features, no compiler extensions in portable code. Use `Status`/`Result<T>` for errors; no exceptions across module or ABI boundaries.
- Do not add dependencies unless the task needs them; register any new one in `docs/dependencies.md`.
- Do not expose secrets, disable checks, or run destructive commands.
- Write the test first for behavior changes and confirm it fails for the right reason. Update directly related documentation and the compatibility matrix.
- Keep error handling explicit; do not hide failures behind success-shaped fallbacks.
- Do not count stubs, TODOs or mocked critical paths as implemented features.

## Before handing off

- Build and run the narrowest relevant tests, then the module's tests, then all tests.
- Review the diff for regressions, accidental files, and unrelated changes.
- Update `docs/progress.md` with the task status and evidence.
- Report what changed, the exact commands and their results, and any remaining limitations. Never report a check that was not run; state which platforms and sanitizers were not covered locally.

## Repository checks

Agent tooling (the command safety hook):

- Windows: `py -3 -m unittest discover -s tests -p "test_*.py" -v`
- macOS/Linux: `python3 -m unittest discover -s tests -p "test_*.py" -v`

C++ engine (presets in `CMakePresets.json`, output in `build/<preset>/`):

- Windows, MSVC: run each command through `tools\msvc.cmd`, which sets up the 64-bit MSVC environment:
  - `tools\msvc.cmd cmake --preset msvc-debug`
  - `tools\msvc.cmd cmake --build --preset msvc-debug`
  - `tools\msvc.cmd ctest --preset msvc-debug`
- Linux and macOS: the same three commands with the preset `linux-gcc`, `linux-clang` or `macos-clang`; sanitizers with `asan` and `tsan` (Clang).
- One test: `ctest --preset <preset> -R <TestSuite.TestName>`.
- Conformance toolset (ADR-0009; downloads SQLite's source tree): preset `msvc-conformance` on Windows (through `tools\msvc.cmd`) or `asan-conformance` with Clang; `ctest --preset <preset>` runs only the tests labelled `conformance`: SQLite's corpus of database files against both engines (a report of every image in `conformance_corpus_report.txt` in the test directory; differences need an entry with a reason in `tests/conformance/manifests/sqlite_corpus.txt`) and the failure sweeps. `SQLITE_MT_CONFORMANCE_SAMPLE=<n>` checks every n-th image.
- Fuzzing (libFuzzer + ASan): preset `msvc-fuzz` on Windows (through `tools\msvc.cmd`) or `fuzz` with Clang; build it, then run e.g. `build/msvc-fuzz/tests/fuzz/byte_reader_fuzz.exe build/msvc-fuzz/corpus -create_missing_dirs=1 -max_total_time=60`. Keep corpora under `build/`.

GitHub Actions (`.github/workflows/ci.yml`) runs on every push and pull request: Windows MSVC (Debug and Release), Linux GCC and Clang, macOS AppleClang, Linux ASan+UBSan and TSan, the conformance toolset (Windows MSVC and Linux ASan+UBSan), the minimum CMake 3.20, a 60-second run of each fuzz target, and the hook tests. All jobs must pass before merging.

## Working with GitHub

- Use the `gh` CLI for pull requests, CI status and logs (`gh run watch`, `gh run view --log-failed`). Unauthenticated API calls are limited to 60 per hour, which polling CI exhausts quickly.
- On CI failures, Linux and macOS jobs also report the first errors as annotations (`tools/ci-annotate.sh`).
- If the CI workflow cancels in-progress runs on a new push (`concurrency: cancel-in-progress`), do not push to a branch, main included, while a run you need as evidence is still going: the push cancels it, and the commit it was checking then has no complete CI result.
- Delete a branch, remote or local, only after its merge succeeded and you have checked it: push main, fetch, and confirm that `origin/main` contains the branch's commits (`git merge-base --is-ancestor <branch> origin/main`, or after a rebase, that `git diff <branch> origin/main` shows only the commits main gained). Run the delete as its own step, never chained after the merge or push, so a failed merge cannot delete the only remote copy.
- The command safety hook also inspects commit messages passed on the command line; a message that mentions a destructive command is blocked. Write such messages to a file and commit with `git commit -F <file>`.
