# Benchmarks

`sqlite_mt_bench` (roadmap M4.5-1; source in [`bench/`](../../bench/)) runs the same workloads through sqlite-mt's C ABI and SQLite 3.55.0's C API (the pinned oracle) with the same durability and data, and checks that both engines leave the same rows.

## Settings

- Every commit durable on both: sqlite-mt always syncs its WAL at commit; SQLite runs with `journal_mode=WAL` and `synchronous=FULL` (on every connection). Pages of 4096 bytes. Files on the local disk, through each engine's own file layer.
- Each workload is set up untimed on a fresh database, run once to warm up, then timed `--repetitions` times (default 5); the table gives operations per second at the median time and the 95th percentile of the times.
- Concurrent writers use each engine's own way: SQLite's `BEGIN IMMEDIATE` (one writer at a time, the others wait in `busy_timeout`), sqlite-mt's `BEGIN` with a retry after a conflict. The row ids of a transaction are drawn before its first attempt, so the final rows do not depend on how many retries an engine needed, and both must give the same checksum.
- Published numbers come from Release builds on the development machine (owner decision, 2026-12-23): Windows 11 with MSVC (`msvc-release`) and WSL Ubuntu 22.04 with Clang, each result with its machine, versions and settings. CI only runs `Bench.Smoke` (scale 0.002, one repetition) to keep the tool working; its numbers mean nothing.

## Running

```
build/msvc-release/bench/sqlite_mt_bench.exe [--scale S] [--repetitions N] [--only NAME] [--json FILE] [--dir DIR]
```

At scale 1 the tables have 100,000 rows. The tool prints a Markdown table and, with `--json`, every measurement; it exits with 1 if the two engines left different rows in any workload.

## Results

The baseline and its profile are M4.5-2's (to come in this directory).
