# Progress

Actual status, evidence and known limitations. Update at the end of every task. A gate is "passed" only with a CI run link or an owner-approved waiver.

## Current milestone: M2 — Concurrent transactions (in memory)

| Task | Status | Evidence |
|---|---|---|
| M2-1 Deterministic interleaving harness | Done and merged (2026-12-18); CI [50326255590](https://github.com/diixo/sqlite-mt/actions/runs/50326255590), all green incl. TSan | Local (MSVC Debug and Release): 129 tests pass; 10 harness self-tests cover order over 200 runs, an overlap detector (no two steps ever run at once), thread ownership, visibility without synchronisation (to be checked again by TSan in CI), exceptions including an empty message, a fatal `ASSERT_*` inside a step, a stuck step (death test) and misuse. Mutation checks: "any actor may run the next step" fails the thread-ownership and stale-value tests; "start the next step before the current one finishes" fails `NoTwoStepsEverOverlap` cleanly in 5 of 5 runs (and crashes the order test on concurrent writes); removing the fatal-assertion check fails `AFatalAssertionInAStepStopsTheSchedule`. Review: 5 findings; asynchronous steps and engine sync points moved to M2-1b and M2-2. |
| M2-1b Asynchronous harness steps | Done and merged (2026-12-18); CI [50341050706](https://github.com/diixo/sqlite-mt/actions/runs/50341050706), all green incl. TSan | Local (MSVC Debug and Release): 139 tests pass. Async self-tests: the acceptance scenario (a step blocked on a latch stays pending until released, then completes), `expect_pending` on a finished step, async exceptions skip later entries, async bodies run on their actor's thread, `ASSERT_*` in an async body stops the script, an async failure during another actor's step returns the first error, a stuck step after an async failure aborts with its label and the cause, an await timeout aborts with its label, misuse (unawaited, awaited twice, a step for an actor with an outstanding async step, `expect_pending` after the await). Mutation checks (each confirmed applied and built): async run synchronously deadlocks the latch test (harness abort); `expect_pending` ignoring completion fails its test; no bounded wait for running bodies before `join` hangs the stuck-step test (`failed to die`). Review: 6 findings, addressed. |
| M2-2 Version chains, snapshots, test sync points | Done and merged (2026-12-18); CI [50349242417](https://github.com/diixo/sqlite-mt/actions/runs/50349242417), all green incl. TSan | Local (MSVC Debug and Release): 167 tests pass. `VersionedTable`: snapshot visibility, tombstones (with their CTS for read sets), read-your-own-writes for point reads through `StagedWrites` (reads from own writes are marked `from_own_writes` and are not read-set entries), scans at a snapshot with per-row CTS and a bounded number of entries examined per batch (resume key; INV-06), `newest_accepted`, increasing CTS enforced. `SnapshotRegistry`: take-and-register in one critical section (atomic by construction; a deterministic GC-race test is planned with GC in M2-8), horizon = min(active, visible_ts), horizon never exceeds a held snapshot under concurrency (TSan in CI). Test sync points (`SQLITE_MT_TEST_POINT`, compiled in only with tests; a handler's destructor waits for running calls): a committer is parked at `install` while a reader still sees the old version. Mutation checks (each applied and built): `<` instead of `<=` in visibility, own writes ignored, horizon without visible_ts, test point removed, no scan visit limit, `from_own_writes` not set, handler destructor not waiting. Review: 9 findings; own-write scans moved to M2-4, GC race test and expiry handles to M2-8. |
| M2-3 Transaction manager | On branch `m2/3-transaction-manager`; CI and review pending | Local (MSVC Debug and Release): 181 tests pass, 14 new. Interleaving tests: lost update and write skew through point reads abort the second committer; disjoint updates both commit; a read-only transaction keeps its snapshot and commits; an absent read conflicts only if the key is live again (insert then delete is fine); a blind write over a newer commit conflicts; delete-then-read-own-delete commits. Lifecycle: commits are visible before `commit()` returns and the next transaction sees them; only writing commits take a CTS (INV-03); writes to several tables share one CTS (INV-02); rollback releases the snapshot. Concurrency: 4 threads x 200 increments with retry lose no update (TSan in CI). Mutation checks (each applied and built): step 1 off, step 3 off, too-strict "still absent", no publish, own reads recorded. |

## M1 — Core (closed)

| Task | Status | Evidence |
|---|---|---|
| M1-1 CMake skeleton | Done and merged (2026-12-18). Verified locally on Windows/MSVC only; other platforms in CI (M1-2) | `tools\msvc.cmd` + presets `msvc-debug` and `msvc-release`: configure, build and `ctest` pass (3 tests). Minimum CMake checked with the official CMake 3.20.6 (SHA-256 verified): configure, build, `ctest` and `--list-presets` pass. Strict C++17: a temporary `std::span` use failed the build (C2039); `config.h` with `SQLITE_MT_BUILDING` stops at its `#error` under `/std:c++20` and compiles under `/std:c++17`; without it (application code) C++20 compiles and C++14 is rejected. Review: 2 findings (DOWNLOAD_EXTRACT_TIMESTAMP needs CMake 3.24; public header rejected C++20 consumers), both fixed. |
| M1-2 CI matrix | Done and merged (2026-12-18); last run on the branch: [50296351610](https://github.com/diixo/sqlite-mt/actions/runs/50296351610), all green | All 10 jobs green in [run 50295717722](https://github.com/diixo/sqlite-mt/actions/runs/50295717722): Windows MSVC Debug and Release, Linux GCC and Clang, macOS AppleClang (macos-15), Linux ASan+UBSan and TSan, CMake 3.20.6, Clang fuzz build plus 60 s run, hook tests. First run: macos-14 runner image no longer supported, switched to macos-15. Test presets now fail when no tests are found. |
| M1-3 `Status`, `Result<T>`, limits | Done and merged (2026-12-18). Verified locally on Windows/MSVC only | `msvc-debug` and `msvc-release`: 42 tests pass, including death tests for every `Result` accessor (checks stay active in Release) and compile-time trait tests (no implicit `Result` from explicit conversions; `Status` rejects non-literal messages). Tests were written first and failed to build without the headers; a mutant `check_limit` (`>=` instead of `>`) was caught. Review: 6 findings (implicit explicit-conversions, valueless variant, missing ceilings, untested branches, unenforced static messages, stale note), all fixed. |
| M1-4 Byte codec, varints, CRC32C | Done and merged (2026-12-18). The last criterion, "libFuzzer target builds in Linux Clang job", was met by the M1-2 `Fuzz (Clang, ASan+UBSan)` job in run 50295717722. Verified locally on Windows/MSVC only | `msvc-debug` and `msvc-release`: 68 unit tests pass (boundaries: empty, exact fit, one byte short, `SIZE_MAX` lengths, varints above 64 bits, too long, truncated and non-canonical; RFC 3720 CRC32C vectors; 10 000-value seeded round trip). Tests were written first and failed to build without the headers. Fuzzing: `msvc-fuzz` preset, `byte_reader_fuzz` ran 848 845 inputs in 61 s with ASan, no failures; a deliberately weakened length check in `read_u32_le` was found by the fuzzer as an ASan heap-buffer-overflow. Clang `fuzz` preset first builds in CI (M1-2). Review: no code defects; 3 findings (open criterion overstated as done, missing corpus directory in the documented fuzz command, unchecked null `ByteView` in `write_bytes`), all addressed. |
| M1-5 In-memory ordered table | Done and merged (2026-12-18); last branch CI run [50307716832](https://github.com/diixo/sqlite-mt/actions/runs/50307716832), all green incl. TSan | Local (MSVC Debug and Release): all tests pass. Writer preference is tested on both reader paths: `WaitingWriterBlocksNewReaders` (`try_lock_shared`) and `BlockingReaderQueuesBehindWaitingWriter` (`lock_shared`, the path `std::shared_lock` uses). Mutation check: making both `lock_shared` and `try_lock_shared` ignore waiting writers fails these tests. Every unit test has a 120 s CTest timeout, so a hang fails instead of stalling. Review: no defects in latch or table; 5 findings (untested `lock_shared` path, overstated claim, readers/writer test could pass without overlap, ASSERT before thread join, notify after unlock) addressed. |
| M1-6 Reference model and property tests | Done and merged (2026-12-18); last branch CI run [50310264854](https://github.com/diixo/sqlite-mt/actions/runs/50310264854), all green | Local (MSVC Debug and Release): 89 tests pass. `OrderedTablePropertyTest` runs 10 fixed seeds x 10 000 random put/erase/get/scan operations against `test_support::ReferenceTable`, checking every result, the size after every put and erase, batch sizes and the `more` flag in both directions. Every random draw is its own statement, so a seed replays the same operations on every compiler; `SQLITE_MT_SEED` accepts decimal or 0x hex and rejects anything else. Mutation checks: an off-by-one start bound, a short batch and a spurious `more=true` are each caught within tens of operations, with the seed in the message. Per-step invariants beyond size (full-table order after each write) are not checked yet. Review: 4 findings, addressed. |
| M1-7 VFS skeleton | Done and merged (2026-12-18); last branch CI run [50309620594](https://github.com/diixo/sqlite-mt/actions/runs/50309620594), all green | Local (MSVC Debug and Release): 100 tests pass, 30 of them for `MemoryVfs`: operations, three crash modes (lose, keep, seeded random with sector-level tearing and random survival of unsynced names), directory-scoped `sync_directory`, removal of open files rejected, `NOT_FOUND`, fault injection on every operation with documented counting, exclusive lock. Mutation checks on the first version: removing the durable copy in `sync()` failed 2 crash tests; not reverting names on `crash()` failed 3. First CI run failed on GCC only (`-Werror=dangling-else` in a test helper), found through the new failure annotations. Review: 11 findings, addressed; open for M3: `open` does not report whether it created the file. No real file I/O yet. |

**Gate M1:** passed on 2026-12-18. CI run [50318714336](https://github.com/diixo/sqlite-mt/actions/runs/50318714336) on `main` (a4de244) is green on every job: strict C++17 builds on Windows MSVC (Debug, Release), Linux GCC and Clang, macOS AppleClang and the minimum CMake 3.20; all unit and property tests pass; ASan+UBSan and TSan are clean; each fuzz target ran 60 s.

## M0 — Discovery (closed)

| Task | Status | Evidence |
|---|---|---|
| M0-1 Requirements | Approved | [`requirements.md`](requirements.md) |
| M0-2 Architecture | Approved | [`architecture.md`](architecture.md) |
| M0-3 ADRs 0001–0005 | Accepted | [`adr/`](adr/) |
| M0-4 Testing strategy, compatibility baseline, threat model | Approved | [`testing/strategy.md`](testing/strategy.md), [`compatibility/matrix.md`](compatibility/matrix.md), [`threat-model.md`](threat-model.md) |
| M0-5 SDLC adapted to C++ | Approved | `AGENT_GUIDE.md`, `.claude/agents/reviewer.md`, `.github/pull_request_template.md` |
| M0-6 Owner decisions | Recorded below | [`m0-review.md`](m0-review.md) |

**Gate M0:** passed on 2026-12-18 by owner approval (the M0 gate is an owner decision, not a CI result).

## Owner decisions

2026-12-18: the project owner accepted all proposed defaults D1–D23 in [`m0-review.md`](m0-review.md) and ADRs 0001–0005. Consequences worth noting:

- D19–D20: installing and signing in to `gh` is still open; WSL stays optional.
- D8: Python 3.11+ must be installed locally before M5.

2026-12-18, later the same day: the owner changed two decisions.

- D7: license is **Apache-2.0** (`LICENSE`, canonical text from apache.org).
- D18: the repository is **public** at https://github.com/diixo/sqlite-mt instead of private. Review flow otherwise unchanged (one pull request per task, owner merges).

2026-12-18, later: the owner renamed the project (D1). The working name `multisqlite` became `sqlite-mt` ("mt" for multithreaded): `sqlite-mt` in documents and CMake, `sqlite_mt` for the C++ namespace, targets, public headers (`include/sqlite_mt/`) and the planned Python package (`import sqlite_mt as sqlite3`, Django backend `sqlite_mt_django`), `SQLITE_MT_` for macros. The README states that the project is independent of SQLite. Commit messages before the rename keep the old name.

## Waivers

None.

## Known limitations

- Only the build skeleton, core types (status, limits, byte codec, CRC32C, latch) and storage building blocks exist. Nothing in the compatibility matrix is implemented.
- GCC, Clang, macOS and sanitizers run only in CI; locally only MSVC is available.
- The local environment has MSVC only; GCC, Clang, TSan and `gh` are not installed. The local Python is 3.10, which is end of life.

## Reviews

- M0 design review, round 1 (`reviewer` subagent): 22 findings, including a critical one (scan validation by key set alone let write skew through). All addressed. External version facts (Django 5.2.8 adds Python 3.14; Python 3.10 end of life) confirmed against djangoproject.com and python.org.
- Round 2 (re-review of the fixes): F1–F10 confirmed fixed or partly fixed; 15 further findings (6 medium, 9 low), e.g. `LIMIT` scans self-conflicting, `get_or_create` inside an outer `atomic()`, cursors losing own writes after commit, long-reader limit not freeing memory. All addressed.
- These are reviews of documents only. The design is verified for real only by the M2 interleaving tests and history checker.
