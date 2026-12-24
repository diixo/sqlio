# Benchmarks

`sqlio_bench` (roadmap M4.5-1; source in [`bench/`](../../bench/)) runs the same workloads through sqlio's C ABI and SQLite 3.55.0's C API (the pinned oracle) with the same durability and data, and checks that both engines leave the same rows.

## Settings

- **Durability:** every commit durable on both. sqlio always syncs its WAL at commit (with group commit: one sync may cover several commits); SQLite runs with `journal_mode=WAL` and `synchronous=FULL` on every connection. Each run checks the file header: 4096-byte pages, WAL mode.
- **In memory:** one workload, "in memory: one insert per commit", runs on a `:memory:` database instead of the file, so neither engine syncs anything: it measures what a commit itself costs (SQLite keeps its default in-memory rollback journal there; sqlio keeps its WAL, in memory). Its rows are checked like a read workload's.
- **Caches:** 8 MiB of page cache on both: sqlio's pager default (`storage/pager.h`; `Limits::max_cache_memory` is not yet passed to it), SQLite's `cache_size=-8192` per connection. No memory-mapped I/O on either side. SQLite readers in WAL mode drop their page cache after another connection's commit; that matters under a writer.
- **SQLite's build:** the pinned amalgamation with `SQLITE_THREADSAFE=1`, `SQLITE_DQS=0`, `SQLITE_OMIT_LOAD_EXTENSION` (`cmake/SqliteOracle.cmake`) and the build type's optimisation, as the library's; at run time `SQLITE_CONFIG_MEMSTATUS` off and `SQLITE_OPEN_NOMUTEX` (one connection per thread).
- **What is timed:** only the work. Connections are opened and statements prepared before the clock starts, and closed after it stops (closing the last sqlio connection checkpoints its WAL, outside the time); threads of a concurrent workload open their connections, then start together. Hashing the rows a read workload returns is inside the time on both.
- **Repetitions:** each workload runs on a fresh database (set up untimed; the OS cache is warm, the engines' caches cold), once to warm up, then `--repetitions` times (default 5) with the two engines in alternating order. The table gives the median rate and the slowest run's time (with few repetitions there is no meaningful 95th percentile).
- **Checks:** a read workload's rows (point reads, range reads, the sorted rows) and a write workload's final table give a checksum, which must be the same on every run and on both engines; the tool exits with 1 otherwise. Reads under a writer read what the writer happened to write, so they are counted (a read counts only if it found its row) but not compared.
- **Concurrent writers** use each engine's own way: SQLite's `BEGIN IMMEDIATE` (one writer at a time, the others wait in `busy_timeout`), sqlio's `BEGIN` with a retry after a conflict; the median number of retries is reported. The rows of a transaction are drawn before its first attempt, so the final rows do not depend on how many retries an engine needed. sqlio's scaling with writers comes from concurrent transactions and from group commit together. Under a writer, each engine's writer commit rate is reported beside the reads, since readers face a different load.
- **Published numbers** come from Release builds on the development machine (owner decision, 2026-12-23): Windows 11 with MSVC and WSL Ubuntu 22.04 with Clang (on the WSL file system, not `/mnt/c`), from the presets `msvc-bench` and `linux-clang-bench` since M4.5-15: Release, the benchmark alone, without the tests and so without the engine's test sync points (`SQLIO_TEST_POINTS`), which a user's Release build does not have either (the M4.5-2 baseline came from `msvc-release` and `linux-clang-release`, with them), each with the machine (CPU, disk, power plan, antivirus exclusions), versions and scale recorded; a published run should take at least about a second per repetition. The tool prints its build: a Debug or sanitizer build is marked as meaningless. CI runs `Bench.Smoke` (scale 0.002, one repetition) in the jobs that run all tests, to keep the tool working; its numbers mean nothing.

## Running

```
cmake --preset msvc-bench && cmake --build --preset msvc-bench
build/msvc-bench/bench/sqlio_bench.exe [--scale S] [--repetitions N] [--only NAME] [--json FILE] [--dir DIR]
```

(`linux-clang-bench` likewise in WSL. The tool is also built with the tests in every other preset, test points included, for `Bench.Smoke`.)

At scale 1 the tables have 100,000 rows. The tool prints a Markdown table and, with `--json`, every measurement; it exits with 1 if the two engines left different rows in any workload.

Use `--only reverse` to measure `SELECT id FROM t ORDER BY id DESC LIMIT 10` on the integer primary key (M4.5-6b). At scale 1 each timed run executes the prepared statement 100,000 times. The tool checks for ten rows and the end of each result, and compares an order-sensitive checksum with SQLite. The unit is complete queries per second.

## Charts

`python tools/bench_charts.py RESULT.json [--title TEXT]` writes two SVG charts beside a JSON result (standard library only): `RESULT-writers.svg` (transactions per second by writer thread count, both engines) and `RESULT-ratios.svg` (sqlio's rate over SQLite's for every workload, on a log scale around 1x). The published ones are committed here with their JSON and shown in the project README.

## Results

### Gate M4.5 (2026-12-23)

After M4.5-5 to M4.5-15 (and M4.5-6b), the same machine and workloads, sqlio at `108fc02`, from the presets without test points (`msvc-bench`, `linux-clang-bench`): scale 1 (100,000 rows), 5 repetitions. Windows ran on mains with the Balanced power plan (the owner was asked for High performance; the plan was not changed); in WSL the disk was slow in this session (SQLite's single-row commits at 178 a second, against 568 at the baseline), so the workloads with a sync per commit are slower on both engines and only their ratios compare. JSON: [Windows](gate-windows-msvc.json), [WSL](gate-linux-clang.json). sqlio's rate over SQLite's:

| Workload | Windows baseline | Windows now | WSL baseline | WSL now |
|---|---|---|---|---|
| insert, one commit each | 1.09 | 1.09 | 0.96 | 1.06 |
| insert, one transaction | 0.02 | 0.10 | 0.02 | 0.10 |
| point reads | 0.25 | 1.03 | 0.18 | 0.80 |
| range reads (100 rows) | 0.11 | 0.17 | 0.12 | 0.19 |
| reverse, ORDER BY id DESC LIMIT 10 | — | 0.87 | — | 0.48 |
| updates (100 per transaction) | 0.20 | 0.77 | 0.22 | 0.82 |
| deletes (100 per transaction) | 0.04 | 0.43 | 0.22 | 0.79 |
| sort, ORDER BY b LIMIT 10 | 0.03 | 0.11 | 0.04 | 0.13 |
| writers, disjoint rows, 1 thread | 0.54 | 1.03 | 0.77 | 1.01 |
| writers, disjoint rows, 2 threads | 0.75 | 1.32 | 0.95 | 0.98 |
| writers, disjoint rows, 4 threads | 0.89 | 1.90 | 1.81 | 2.07 |
| writers, disjoint rows, 8 threads | 0.85 | 2.32 | 2.78 | 4.56 |
| writers, a shared hot set, 4 threads | 0.91 | 1.84 | 1.40 | 1.35 |
| point reads under a writer, 4 readers | 0.75 | 1.78 | 0.13 | 0.43 |

![The baseline and now, WSL](gate-linux-clang-compare.svg)

![The baseline and now, Windows](gate-windows-msvc-compare.svg)

![Concurrent writers, WSL](gate-linux-clang-writers.svg)

![Concurrent writers, Windows](gate-windows-msvc-writers.svg)

What moved them, by task (each measured on its own in `docs/progress.md`): a page checked once (M4.5-9, point reads 2.5x), leaves changed in place and space as SQLite allocates it (M4.5-10, M4.5-10b: the batched INSERT 2x, UPDATE 1.6x), the scans' copies and unused columns gone (M4.5-6: range reads 1.3x, the sort 1.5x), descending rowid scans streamed (M4.5-6b: `ORDER BY id DESC LIMIT 10` from about 53 ms a query to 0.48x SQLite; the sort 1.8x), pages being written checked once between changes (M4.5-14: the batched INSERT 1.4x), bindings kept (M4.5-13: point reads 1.5x), a pager cache without one lock (M4.5-5: reads under a writer 2.2x). Still behind SQLite: the batched INSERT (0.10x), range reads (0.17x to 0.19x) and the sort (0.11x to 0.13x), whose cost is per row in the scan and the expression evaluation, which M6 rewrites and M10 takes up (owner, 2026-12-23).

The writers in WSL with 2 threads (0.98x) gained nothing in this session, as at the baseline (0.95x): with the disk this slow, two commits rarely share a sync; 4 and 8 threads did (2.07x and 4.56x).

### Baseline (M4.5-2, 2026-12-23)

sqlio as of M4.5-1 (the code of bffd6d3) against SQLite 3.55.0, scale 1 (100,000 rows), 5 repetitions. One machine: Intel Core i7-12700H (14 cores, 20 threads), 32 GiB, NVMe SSD; Windows 11 Pro on NTFS, Balanced power plan, Defender real-time protection on; WSL 2 Ubuntu 22.04 (kernel 6.6.87.2) on ext4 inside its virtual disk. JSON: [Windows, MSVC 19.44](baseline-windows-msvc.json), [WSL, Clang 14](baseline-linux-clang.json).

| Workload | Windows: sqlio / SQLite | WSL: sqlio / SQLite |
|---|---|---|
| insert, one commit each | 1.09 | 0.96 |
| insert, one transaction | 0.02 | 0.02 |
| point reads | 0.25 | 0.18 |
| range reads (100 rows) | 0.11 | 0.12 |
| updates (100 per transaction) | 0.20 | 0.22 |
| deletes (100 per transaction) | 0.04 | 0.22 |
| sort, ORDER BY b LIMIT 10 | 0.03 | 0.04 |
| writers, disjoint rows, 1 thread | 0.54 | 0.77 |
| writers, disjoint rows, 2 threads | 0.75 | 0.95 |
| writers, disjoint rows, 4 threads | 0.89 | 1.81 |
| writers, disjoint rows, 8 threads | 0.85 | 2.78 |
| writers, a shared hot set, 4 threads | 0.91 | 1.40 |
| point reads under a writer, 4 readers | 0.75 | 0.13 |

![Concurrent writers, WSL](baseline-linux-clang-writers.svg)

![Concurrent writers, Windows](baseline-windows-msvc-writers.svg)

![Every workload, WSL](baseline-linux-clang-ratios.svg)

![Every workload, Windows](baseline-windows-msvc-ratios.svg)

Smaller tables gave sqlio more: a Release run of the writers on Windows at scale 0.2 (20,000 rows) measured 1.38x SQLite with 2 threads, 2.10x with 4 and 3.03x with 8. With 100,000 rows SQLite's rate fell by about a third and sqlio's by about two thirds: the commit costs more CPU as the tree grows (below).

### Profile (M4.5-2)

perf in WSL (Clang Release with frame pointers), counting only the samples inside each workload's sqlio calls; strace for system calls and their times.

- **Every page access re-checks the whole page.** `btree::read_page` verifies a page's layout (every cell's extent, sorted, no overlap) each time a page is read, at each level of every descent: 65% of point reads, 57% of an UPDATE workload (its commit included), 18% of a full scan. SQLite checks a page once, when it enters its cache, and checks overlaps only with `SQLITE_CELLSIZE_CHECK`. Pages are immutable shared copies here (`PageRef`), so a check can be kept with the page.
- **A leaf is decoded and rebuilt for each row written.** `btree::insert_row` loads every cell of the leaf into a vector and writes the page back: 47% of the batched INSERT, 30% of the UPDATE workload's commit. It runs at apply, under the commit mutex, so it also caps concurrent writers.
- **The commit reads each written row again.** Validation looks up the newest committed version of every written key, reaching the B-tree for rows that have no in-memory version (`VersionedTable::newest_accepted` → `btree::find_row`): 28% of the UPDATE workload.
- **Scans copy every row.** A table scan hands rows over as pairs of strings, built and grown per row, then decodes every column: about 30% of the sort, beside `read_page`. The sort then orders all rows for `LIMIT 10`.
- **A statement binds its table on every execution** (`Statement::bind_in`, a catalog lookup): 5-9% of short statements.
- **I/O is not where single writers lose.** Per commit both engines write the same bytes and make one `fsync` of the WAL of about the same duration; sqlio makes one `pwrite` per commit where SQLite makes about 15. The writer thread of SQLite is almost never on the CPU outside the sync; sqlio's spends about 0.5 ms per transaction on it (the items above).
- **Windows does not overlap commits** (0.89x with 4 writers, against 1.81x in WSL on the same machine). A hypothesis to test first: on NTFS a write that extends the file waits for a running `FlushFileBuffers` on it, so the next commit's WAL append, made under the commit mutex, waits for the previous sync, and group commit has nothing to group. SQLite's answer is to grow a file in chunks (`SQLITE_FCNTL_CHUNK_SIZE`). *Update (M4.5-11): refuted, and the figure did not reproduce; see below.*
- **Retries on a hot set** were 33,857 in WSL for 4 writers (3,394 on Windows): conflicts are found late and retried at once.
- Not the cause, checked: the periodic garbage collection (no change with it off) and WAL truncation (only at close).

### Windows writers (M4.5-11, 2026-12-23)

The baseline's Windows figures for concurrent writers (0.89x SQLite with 4 threads, 0.85x with 8) did not reproduce. The baseline code itself (`ac9df54`, built again) measured, in the same session as `main` after M4.5-10, 2.0x to 2.4x SQLite with 4 writers and 3.9x to 4.1x with 8, as `main` did (2.0x to 2.2x and 3.8x to 4.2x, three runs). The disk of the development machine changes speed several times over between sessions (SQLite's own rate for one writer ranged from about 300 to 1,600 commits a second), and the baseline run caught a bad moment for these workloads; the published JSON stays as it was measured and the Gate M4.5 run replaces it.

The hypothesis was tested apart from sqlio with a probe: one thread writing 32 KiB and calling `FlushFileBuffers` in a loop, another timing its own 32 KiB writes to the same file. On a synchronous handle each write waited for the flush (median 9 to 52 ms against 2.3 ms per flush), whether it extended the file or not; on a second handle to the same file, or on another file, writes took 60 to 130 us. With `FILE_FLAG_OVERLAPPED`, which the VFS has used since M3-14 for this reason, writes took 60 to 90 us in both cases: appends do not wait for a sync, so growing the WAL in chunks would not change anything.

### Ranked optimisations (approved by the owner, 2026-12-23)

| Rank | Change | Workloads it should move | Roadmap task |
|---|---|---|---|
| 1 | Check and parse a page once, when the pager caches it, not on every read | all reads, UPDATE, DELETE, every commit | M4.5-9 |
| 2 | Change a leaf in place (insert, replace or remove one cell as SQLite's `insertCell`/`dropCell`), rebuilding only to split or defragment | batched INSERT, UPDATE, DELETE, commit time under the mutex (concurrent writers) | M4.5-10 |
| 3 | Windows: test the hypothesis above, then grow the WAL in chunks (done: refuted, nothing to change) | Windows writers | M4.5-11 |
| 4 | Validate without re-reading the B-tree: keep, per written key, what the transaction saw | UPDATE, DELETE, writers | M4.5-3, M4.5-4 |
| 5 | The adaptive single-writer path, measured after 1, 2 and 4 | one writer | M4.5-8 |
| 6 | Scans without a copy per row, decoding only the columns used | range reads, sort | M4.5-6 |
| 7 | ORDER BY ... LIMIT k with a k-element heap (from M10) | sort | M4.5-12 |
| 8 | Keep a statement's binding while the schema does not change | short statements | M4.5-13 |
| 9 | The WAL frame index by hash; then readers under a writer profiled again | reads under a writer | M4.5-5 |
| 10 | The bounded schema cache (memory, not speed) | DDL | M4.5-7 |

Also seen, minor: closing a database syncs twice even when its WAL is empty. Every change is measured before and after with the workloads it targets; the baseline above stays as published, and the full suite is run again at Gate M4.5.
