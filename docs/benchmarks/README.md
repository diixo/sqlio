# Benchmarks

`sqlite_mt_bench` (roadmap M4.5-1; source in [`bench/`](../../bench/)) runs the same workloads through sqlite-mt's C ABI and SQLite 3.55.0's C API (the pinned oracle) with the same durability and data, and checks that both engines leave the same rows.

## Settings

- **Durability:** every commit durable on both. sqlite-mt always syncs its WAL at commit (with group commit: one sync may cover several commits); SQLite runs with `journal_mode=WAL` and `synchronous=FULL` on every connection. Each run checks the file header: 4096-byte pages, WAL mode.
- **Caches:** 8 MiB of page cache on both: sqlite-mt's pager default (`storage/pager.h`; `Limits::max_cache_memory` is not yet passed to it), SQLite's `cache_size=-8192` per connection. No memory-mapped I/O on either side. SQLite readers in WAL mode drop their page cache after another connection's commit; that matters under a writer.
- **SQLite's build:** the pinned amalgamation with `SQLITE_THREADSAFE=1`, `SQLITE_DQS=0`, `SQLITE_OMIT_LOAD_EXTENSION` (`cmake/SqliteOracle.cmake`) and the build type's optimisation, as the library's; at run time `SQLITE_CONFIG_MEMSTATUS` off and `SQLITE_OPEN_NOMUTEX` (one connection per thread).
- **What is timed:** only the work. Connections are opened and statements prepared before the clock starts, and closed after it stops (closing the last sqlite-mt connection checkpoints its WAL, outside the time); threads of a concurrent workload open their connections, then start together. Hashing the rows a read workload returns is inside the time on both.
- **Repetitions:** each workload runs on a fresh database (set up untimed; the OS cache is warm, the engines' caches cold), once to warm up, then `--repetitions` times (default 5) with the two engines in alternating order. The table gives the median rate and the slowest run's time (with few repetitions there is no meaningful 95th percentile).
- **Checks:** a read workload's rows (point reads, range reads, the sorted rows) and a write workload's final table give a checksum, which must be the same on every run and on both engines; the tool exits with 1 otherwise. Reads under a writer read what the writer happened to write, so they are counted (a read counts only if it found its row) but not compared.
- **Concurrent writers** use each engine's own way: SQLite's `BEGIN IMMEDIATE` (one writer at a time, the others wait in `busy_timeout`), sqlite-mt's `BEGIN` with a retry after a conflict; the median number of retries is reported. The rows of a transaction are drawn before its first attempt, so the final rows do not depend on how many retries an engine needed. sqlite-mt's scaling with writers comes from concurrent transactions and from group commit together. Under a writer, each engine's writer commit rate is reported beside the reads, since readers face a different load.
- **Published numbers** come from Release builds on the development machine (owner decision, 2026-12-23): Windows 11 with MSVC (`msvc-release`) and WSL Ubuntu 22.04 with Clang (`linux-clang-release`, on the WSL file system, not `/mnt/c`), each with the machine (CPU, disk, power plan, antivirus exclusions), versions and scale recorded; a published run should take at least about a second per repetition. The tool prints its build: a Debug or sanitizer build is marked as meaningless. CI runs `Bench.Smoke` (scale 0.002, one repetition) in the jobs that run all tests, to keep the tool working; its numbers mean nothing.

## Running

```
build/msvc-release/bench/sqlite_mt_bench.exe [--scale S] [--repetitions N] [--only NAME] [--json FILE] [--dir DIR]
```

At scale 1 the tables have 100,000 rows. The tool prints a Markdown table and, with `--json`, every measurement; it exits with 1 if the two engines left different rows in any workload.

## Charts

`python tools/bench_charts.py RESULT.json [--title TEXT]` writes two SVG charts beside a JSON result (standard library only): `RESULT-writers.svg` (transactions per second by writer thread count, both engines) and `RESULT-ratios.svg` (sqlite-mt's rate over SQLite's for every workload, on a log scale around 1x). The published ones are committed here with their JSON and shown in the project README.

## Results

The baseline and its profile are M4.5-2's (to come in this directory).
