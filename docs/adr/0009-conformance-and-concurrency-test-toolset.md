# ADR-0009: Conformance and concurrency test toolset — reuse SQLite's public tests through one differential harness, and add the concurrency tests SQLite does not have

**Status:** Accepted (2026-12-20, project owner). **Requirements:** FR-FMT-01…06, FR-DUR-01…06, FR-TX-04, FR-API-01, NFR-SEC-01, NFR-REL-01, NFR-PERF-01, NFR-DEP-01. **Spec:** §12. Builds on [ADR-0007](0007-sqlite-format-3-compatibility.md) (SQLite as the test oracle) and [ADR-0008](0008-sqlite-api-equivalents-and-exclusive-transactions.md) (the C API equivalents).

## Context

sqlite-mt promises SQLite format 3 files and SQLite behaviour, with many concurrent writers. The owner asked to measure coverage against SQLite's own tests, and to adapt them to concurrency.

What SQLite has, as described at sqlite.org/testing.html (figures for 3.42.0):

- **TCL tests.** Public domain. 51,445 test cases in 1,390 scripts, parameterized into millions of runs. They drive SQLite through its Tcl interface (`testfixture`, built from SQLite's C API plus 27.2 KSLOC of C test glue). Many of them test internals: the pager, the rollback journal, exact error messages and test-only hooks.
- **TH3.** Proprietary (licensed): 50,362 C test cases that reach 100% MC/DC branch coverage. Not available to us.
- **SQL Logic Test (SLT).** 7.2 million queries whose results are compared between database engines; SQL scripts only.
- **dbsqlfuzz.** Proprietary fuzzer. Its historical finds, and those of AFL and OSS-Fuzz, are kept as database files in the SQLite source tree and rerun by `fuzzcheck`.
- **`threadtest3.c`, `mptester.c`:** multi-thread and multi-process stress tests.
- **`speedtest1.c`:** a performance benchmark.
- **Fault testing:** out-of-memory failure at the N-th allocation, a VFS that fails the N-th I/O operation, and crash simulation that reorders and corrupts unsynced writes. Failures are also stacked (an I/O error while recovering from a crash).

Three facts shape the decision:

1. Almost all of SQLite's public tests drive SQL or the C API. Until M4 sqlite-mt has neither: it has storage, transactions and a C++ API. Only file-level material (database files, crash and fault ideas) applies now.
2. SQLite has one writer at a time, so its tests never check concurrent writers, snapshot validation or commit ordering. That is exactly where sqlite-mt can go wrong (ADR-0001). Those tests must be our own.
3. We already have parts of the toolset: the pinned SQLite oracle (`OracleDb`), MemoryVfs crash and fault injection, test points, and the serializability history checker.

## Options considered

**A. Copy SQLite's tests into our tree and make them pass one by one.** This gives the most direct comparison, but it is not possible before M4. The TCL tests would also bring a Tcl dependency and their internals-specific checks, and copied files go stale when we move to a new pinned SQLite version.

**B. Write our own suites only.** Everything fits our design, but we would rediscover cases SQLite found over twenty years, and nothing would measure how close we are to SQLite.

**C. One differential harness. SQLite's public suites are fetched, not copied, and run through it by milestone, with a manifest of what passes. Separate concurrency and benchmark layers are our own.** This costs a harness and manifests to maintain, but every imported suite and every future check uses the same comparison with the pinned SQLite.

## Decision

Option C. A conformance toolset in `tests/conformance/`, separate from the unit tests, with five layers.

1. **Differential harness (the base).**
   - A workload runs on sqlite-mt and on the pinned SQLite 3.55.0, and the two results are compared. A workload is a sequence of API operations now, and SQL from M4.
   - What is compared: results, error classes (through the mapping of ADR-0008), and the files themselves. That means `PRAGMA integrity_check` on files sqlite-mt wrote, and each engine reading the other's files after a close and after a crash.
   - Every difference is either a bug or an entry in the manifest with a reason.
   - `OracleDb` becomes this harness's oracle side.

2. **Imported SQLite suites, by milestone.**
   - A CMake step fetches the SQLite source tree of the pinned version, with a verified hash, into `build/_deps`. As with the amalgamation, nothing is committed.
   - Each suite has a manifest in `tests/conformance/manifests/`. For each case it records pass, skip with a reason (not applicable, unsupported by design, internals-specific), or expected difference with a reason.
   - The pass count and the skip reasons are reported per run, so coverage relative to SQLite is a number that can only grow. A case that passed and then fails is a regression.
   - The suites:
     - **M3 (now):** the database files of SQLite's fuzz corpus and test tree. sqlite-mt opens each file. It must reach the same verdict as SQLite (readable, `CORRUPT`, or read-only for unsupported content), never crash, and return the same rows where both read them. This exercises the format, recovery and b-tree reading against inputs that once broke SQLite.
     - **M4:** an SLT runner over the SQL subset sqlite-mt supports. The manifest grows with the subset.
     - **M6** (moved from M4 by the owner, 2026-12-20: these need indexes, joins, aggregates and PRAGMAs, so on the M4 subset nearly everything would be skipped): a `testfixture` built over sqlite-mt's C API equivalents (ADR-0008), which runs the TCL scripts. Internals-specific scripts are skipped with a reason.
     - **M6:** a port of `threadtest3` (moved from M4 likewise); `mptester` in M8, for several processes.

3. **Fault testing in SQLite's style.**
   - What we already have stays: MemoryVfs failure at the N-th operation, torn writes, and crashes keeping or losing unsynced data.
   - New: failure at the N-th allocation (`std::bad_alloc`, via a counting operator new in a test build), so that every allocation point is shown to keep the database consistent.
   - New: stacked failures, for example an I/O error or out-of-memory during recovery from a crash.

4. **Concurrency layer (sqlite-mt's own).**
   - **SQL histories.** SLT and TCL workloads run from N connections at once. The results must equal a serial run on SQLite in sqlite-mt's commit order. This is the history checker lifted from operations to SQL (FR-TX-04).
   - **Deterministic scheduler.** It is built on the test points and chooses the interleaving of threads from a seed, so every failure replays.
   - **Soak runs.** Writers, readers, cursors, garbage collection, expiry, checkpoints, failing commits and crashes run for a fixed time with a serializability check. They run under TSan and ASan.

5. **Benchmarks, kept apart from correctness.**
   - `speedtest1` is ported in M7 (it needs indexes and joins) and compared with SQLite single-threaded.
   - Our own concurrent-writer benchmark (M7, NFR-PERF-01) measures throughput and latency percentiles for N writers, with the same durability as the SQLite WAL baseline.

**Running.**
- Everything has the CTest label `conformance`, with a `conformance` preset. It runs locally on Windows (MSVC, ASan available) and on Linux.
- CI runs a short sample on every push and the full set nightly. (M3-15: the corpus and the sweeps take seconds, so CI runs all of them on every push, on Windows MSVC and Linux ASan+UBSan; the sample variable stays for slower suites.)
- The concurrency layer needs TSan, which MSVC lacks, so its full runs are on Linux (CI or WSL).
- Every run prints its seeds and the pinned SQLite version.

### Amendment (M4-11b, 2026-12-22, project owner)

The SQL Logic Test subset is committed instead of fetched: `tests/conformance/slt/` holds 27 scripts (23.4 MB; `test/evidence`, `select1`-`select5` and the first ten of `test/random/expr`) byte for byte as the mirror `gregrahn/sqllogictest` publishes them at commit `c93ac41`, with each file's SHA-256 in its README.md, checked by a test. Reasons: CI does not download them on every run, and does not depend on a third-party mirror or on sqlite.org's fossil server, which refused automated requests. The rest of SLT (`index`, `random/aggregates`, `groupby`, `select`, the other `random/expr` files) is not committed; `sqlite_mt_slt` runs any file of a checkout. The manifest is `tests/conformance/manifests/slt.txt`: per file the pass, skip, fail and not-for-SQLite counts, which must match exactly, and every failure with its reason. M4-11b result: 51,569 records pass, 59,746 are skipped (outside the M4 subset: aggregate functions, DISTINCT, subqueries, joins, indexes, views, triggers, and the records after such a statement), none fails.

### Amendment (M4-12, 2026-12-22, project owner)

The SQL histories of layer 4 run generated transactions, not SLT or TCL scripts: per seed the tables of the M4-11a generator, then for each of 2, 4 or 8 connections a list of transactions (one autocommit statement, or BEGIN, one to five SELECT, INSERT, UPDATE or DELETE statements and COMMIT, sometimes ROLLBACK) on the generator's small key range, so that they conflict (`tests/conformance/sql_history`). Each session tells where its transactions sit in the engine's serial order (`api::TransactionRecord`: snapshot, commit timestamp, serialization point). After the run, committed read-write transactions are replayed on SQLite in commit order and read-only ones after the commit they are serialized at, each statement compared as the differential harness compares it; transactions that did not commit are replayed at their snapshot up to their first failed statement; the commit timestamps must be consecutive and the final rows equal. Since M4-13b the transactions also hold DDL (the generator's DROP and CREATE of a workload table, or CREATE IF NOT EXISTS) and begin with `BEGIN DEFERRED`, `IMMEDIATE` or `EXCLUSIVE` now and then; a statement that gets `SNAPSHOT_TOO_OLD` because another connection dropped the table is not compared in a read-only transaction or one that did not commit (in a committed read-write transaction it is a difference: its commit must have failed), an autocommit statement that failed to prepare is not compared (its error comes from the schema of a read transaction the session does not record), and a BEGIN IMMEDIATE/EXCLUSIVE that times out on the writer token runs nothing; the generator always names the key in an INSERT (with DDL a table can differ from the generator's model, and an INSERT without a column list could leave a rowid to allocate, which the engines do differently by design). SLT scripts stay single-connection: after their setup they are almost all SELECT, so running them from many connections adds little concurrency. These tests carry the CTest label `conformance-concurrency` (CTest's `-L` matches labels by regular expression, so the conformance presets run them too), and the CI job "Conformance (Linux TSan)" (preset `tsan-conformance`) builds and runs only them under ThreadSanitizer.

## Consequences

- Coverage relative to SQLite becomes measurable: pass and skip counts per imported suite, published in `docs/progress.md` at each milestone gate.
- Every new check is a workload plus a comparison with SQLite, instead of hand-written expected values.
- New costs:
  - the manifests must be kept honest (a skip needs a reason, and skips are reviewed at each gate);
  - a Tcl build dependency for `testfixture` (test-only, listed in `dependencies.md`);
  - nightly CI time.
- SQLite's internals-specific tests will remain skipped. "Coverage not worse than SQLite" therefore means: no difference from SQLite on the cases that apply. It does not mean that every SQLite test passes. TH3's MC/DC coverage is not reachable this way. Our own branch coverage is measured separately.

## Verification

- M3-15 lands the harness and the fuzz-corpus run with its manifest: every file gives the same verdict as SQLite, or appears in the manifest with a reason. Three outcomes are allowed by design and only counted, with their reasons in the manifest's header: files SQLite refuses at its schema's SQL that sqlite-mt opens (it parses no SQL until M4), files SQLite's integrity_check rejects where sqlite-mt's stricter checks refuse with CORRUPT what SQLite still reads (never other data), and checks SQLite's step budget cut off.
- Each later milestone gate lists the pass and skip counts of the suites it brings.
- A skip whose reason no longer holds is turned back into a test.

## Revisit when

- TH3 becomes available to the project.
- SQLite changes how its test tree or corpora are published.
- The `testfixture` shim needs so many skips that SLT and our own SQL histories cover more for less.
