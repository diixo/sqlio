# Roadmap and backlog

**Status:** Approved at the M0 review; M1–M4 refined with the owner (recorded in [`progress.md`](progress.md)). Milestones and gates come from spec §12; a milestone starts only after the previous gate passes or a waiver is recorded in [`progress.md`](progress.md) (CON-11).

Each task is one reviewable pull request (a vertical slice where possible). "Accept" lists the evidence that closes it. M1–M4 are detailed; later milestones are refined at the end of the milestone before them.

## M0 — Discovery

| ID | Task | Deliverable | Accept |
|---|---|---|---|
| M0-1 | Requirements with IDs, ambiguities, proposed resolutions | [`requirements.md`](requirements.md) | Owner review |
| M0-2 | Architecture, lifecycle, invariants, interfaces | [`architecture.md`](architecture.md) | Owner review |
| M0-3 | ADRs 0001–0005 | [`adr/`](adr/) | Owner accepts or changes each |
| M0-4 | Testing strategy, compatibility baseline, threat model | [`testing/strategy.md`](testing/strategy.md), [`compatibility/matrix.md`](compatibility/matrix.md), [`threat-model.md`](threat-model.md) | Owner review |
| M0-5 | SDLC adapted to C++ (agent rules, reviewer checklist, ADR and PR templates) | `AGENT_GUIDE.md`, `.claude/`, `.agents/`, `.github/` | Owner review |
| M0-6 | Owner decisions | [`m0-review.md`](m0-review.md) answered | **Gate M0:** decisions recorded in `progress.md` |

## M1 — Core

Goal: a strict C++17 build on all CI platforms with the foundations M2 needs. No transactions, no files.

| ID | Task | Depends on | Accept | Requirements |
|---|---|---|---|---|
| M1-1 | CMake skeleton: root `CMakeLists.txt`, presets (MSVC, GCC, Clang, ASan, TSan), `cxx_std_17`, warnings as errors, GoogleTest pinned via FetchContent, one smoke test, `docs/dependencies.md` | M0 | `ctest` passes locally with MSVC; a deliberate C++20 construct fails the build (checked once, recorded in the PR) | CON-01, CON-02, NFR-DEP-01 |
| M1-2 | CI matrix: Windows/MSVC, Linux GCC + Clang, macOS, Linux ASan+UBSan, Linux TSan, one job on the minimum CMake 3.20, Linux Clang `fuzz` preset build plus a short run of each fuzz target; hook tests keep running | M1-1 | All jobs green on the PR | NFR-PORT-01, NFR-REL-01 |
| M1-3 | `core`: `Status`, `Result<T>`, error codes, limits struct | M1-1 | Unit tests for every code path, including moved-from and error propagation | FR-TX-06, NFR-SEC-02 |
| M1-4 | `core`: bounded `ByteReader`/`ByteWriter`, little-endian fixed ints, varint, CRC32C | M1-3 | Unit tests at every boundary (empty, exact fit, one short, overflowing varint); known CRC32C vectors; libFuzzer target builds in Linux Clang job | FR-DUR-05, INV-10, NFR-SEC-01 |
| M1-5 | `storage`: in-memory ordered table behind a project-owned writer-preferring latch, get/put/erase/batched range scan | M1-3 | Unit tests; concurrent readers + one writer test passes in the CI TSan job; writer is not starved by a stream of readers | FR-TX-01 (base), INV-06 |
| M1-6 | Reference model + property test harness (seeded, replayable) | M1-5 | 10 000 random operations per seed match the model for the fixed CI seed set | testing strategy |
| M1-7 | `vfs` skeleton: interface for positional read/write, sync, lock; in-memory implementation with fault-injection hooks | M1-3 | Unit tests; no real file I/O yet | FR-DUR-06 (base) |

**Gate M1:** strict C++17 build on the full CI matrix; deterministic unit and property tests pass; ASan/UBSan and TSan clean.

## M2 — Concurrent transactions (in memory)

Goal: prove the central requirement before persistence: disjoint writers execute concurrently and commit; every anomaly is caught.

| ID | Task | Depends on | Accept | Requirements |
|---|---|---|---|---|
| M2-1 | Deterministic interleaving harness | M1 | Harness self-test: a scripted two-thread schedule runs in the stated order every time | NFR-REL-01 |
| M2-1b | Asynchronous steps for the harness: `step_async` starts a body on its actor's thread and lets the script continue; a later step awaits it (with the step timeout) and can assert it is still pending | M2-1 | Self-tests: a step blocked on a latch stays pending until another actor releases it, then completes; an await that exceeds the timeout fails with the step's label | NFR-REL-01 |
| M2-2 | Version chains per key, snapshot reads, install at CTS; snapshot registry (atomic take-and-register); test-only sync points in the engine (a named point where a schedule can park a thread and release it later) | M1-5, M2-1b | Unit tests: visibility by snapshot, tombstones, own-writes | FR-TX-03, FR-TX-07, INV-01 |
| M2-3 | `TransactionManager`: begin/commit/rollback, read set, write set, commit critical section, point-read validation, acknowledge only when visible | M2-2 | Interleaving tests: lost update and point-read write skew abort the second committer; disjoint updates both commit; a committed transaction's next transaction sees its writes | FR-TX-01, FR-TX-04, FR-TX-05, INV-02, INV-03 |
| M2-4 | Scan sets with visited `(key, CTS)` pairs and range re-validation excluding own writes; scans overlay the transaction's own staged writes (FR-TX-07 for scans); covered ranges need an inclusive end (or the successor key) | M2-3 | Interleaving tests: phantom insert, phantom delete, delete plus insert, and scan-based write skew with value-only updates ("doctors on call") are caught; inserts outside a scanned range do not conflict; single-threaded write-then-scan, delete-then-scan and `LIMIT` scan then write commit | FR-TX-04, FR-TX-07 |
| M2-5 | Inserts and uniqueness: absent-key reads, per-table rowid counter advanced by explicit ids, `CONSTRAINT` vs `CONFLICT` reporting | M2-3 | Concurrent inserts of the same key: exactly one commits, the other gets `CONSTRAINT`; insert, then a concurrent insert and delete of the same key: `CONFLICT`; insert of an already committed key fails at the statement; of different keys: both commit; an explicit id ahead of the counter does not make later implicit inserts fail; the counter saturates instead of overflowing | FR-TX-02, FR-TX-04 |
| M2-6 | Concurrency proof: in-engine execution intervals, N threads × disjoint rows | M2-3 | Test asserts overlapping intervals and all commits for N = 2, 4, 8 | FR-TX-02 |
| M2-7 | History recorder and serializability checker | M2-4, M2-5 | 1 000 random concurrent histories per CI run replay correctly in CTS order | FR-TX-04, INV-04 |
| M2-8 | Garbage collection with horizon `min(active ∪ {visible_ts})` in bounded batches; per-registration snapshot handles so that expiry can remove registrations which their owners release later; `SNAPSHOT_TOO_OLD` limits on snapshot lag (in commits) and on memory held by old versions; a deterministic test (with a test sync point) that a snapshot being taken during a GC pass keeps its versions | M2-3 | Old reader keeps seeing its snapshot while writers churn; a snapshot registered during a GC pass keeps its versions; exceeding a limit gives `SNAPSHOT_TOO_OLD` on read and on the commit of a read-write transaction, never wrong rows, and an expired registration no longer pins memory; GC runs in bounded batches; memory returns after readers end; ASan clean | FR-TX-08, INV-05 |
| M2-8b | Cursor snapshot registrations: a statement keeps its own registration after its transaction commits; at commit its remaining range joins the scan set and a frozen copy of the transaction's writes in that range is kept | M2-8 | A cursor read after commit returns the state at the transaction's commit point, including its own writes; an open cursor whose unread range changed concurrently makes the commit conflict; a leaked cursor no longer pins memory once expired | FR-TX-08 |
| M2-9 | Connection object, one transaction per connection, misuse detection, interrupt flag, autocommit retry rules (a conflict must report the CTS it conflicted with, so a retry can wait for it to become visible) | M2-3 | Concurrent use of one connection returns `MISUSE`; interrupt aborts a long scan; an autocommit statement is retried after a conflict only if nothing reached the caller; the wait before a retry ends on timeout | FR-TX-01, FR-TX-06 |
| M2-10 | Scheduler skeleton: bounded pool with help-while-waiting | M1-3 | Nested task test on a pool of size 1 completes | spec §5.2 |
| M2-11 | Metrics counters | M2-3 | Counters change as expected in tests | NFR-OBS-01 |

**Gate M2:** concurrent disjoint writes proven (M2-6); conflict, phantom and write-skew tests and the history checker pass; TSan clean.

## M3 — Durable storage in SQLite format 3

Goal: committed transactions survive crashes, on files that SQLite 3 can open and that SQLite 3 created ([ADR-0007](adr/0007-sqlite-format-3-compatibility.md)). Refined from the M3 row below on 2026-12-19, approved by the owner.

| ID | Task | Depends on | Accept | Requirements |
|---|---|---|---|---|
| M3-1 | Stable table ids instead of addresses in the commit lock order and validation (candidate: the SQLite root page number) | M2 | Commit order of tables no longer depends on addresses; existing concurrency and history tests pass | FR-TX-02, INV-02 |
| M3-2 | `docs/file_format/spec.md`: the supported subset of SQLite format 3 and SQLite's WAL format, with references to the sqlite.org documents; **owner approval before any persistence code** | ADR-0007 | Owner approves the spec; unsupported content and the read-only rule are listed | CON-08, FR-FMT-01…06 |
| M3-3 | Test oracle: a pinned SQLite 3 amalgamation (public domain), test-only, fetched with a verified hash; helpers that create and inspect databases in tests | M3-2 | A test creates a database with SQLite and reads its header back; `dependencies.md` lists it as tests only | FR-FMT-01, FR-FMT-02, NFR-DEP-01 |
| M3-4 | SQLite codecs: big-endian integers, SQLite varints, record format and serial types; fuzz targets | M3-2, M3-3 | Byte-for-byte agreement with records SQLite writes; every boundary case; fuzzing in CI | FR-FMT-06, FR-DUR-05 |
| M3-5 | Real VFS for Windows and POSIX: positional I/O, sync, SQLite's locking protocol, file identity, non-inheritable handles, `fork` detection | M1-7 | A SQLite process gets `SQLITE_BUSY` on a file we hold; a second sqlite-mt process is rejected; fault injection still available | FR-FMT-04, FR-DUR-06 |
| M3-6 | Pager: header validation, page size, bounded page cache, freelist; detection of unsupported content (encoding, auto-vacuum, reserved bytes, ...) that makes a file read-only | M3-4, M3-5 | Files from SQLite open; corrupt headers fail with `CORRUPT`; unsupported content opens read-only | FR-FMT-05, FR-DUR-05 |
| M3-7 | Reading table and index B-trees, including overflow pages | M3-6 | Content of databases created by SQLite (several page sizes, overflow records, indexes) reads back identically | FR-FMT-01 |
| M3-8 | Writing table b-trees: insert, update and delete by rowid, page splits (the root keeps its page number), removal of emptied pages, overflow chains, page allocation from the freelist, header upkeep; writes go straight to the database file until the WAL (M3-9); writing a table that has indexes is `UNSUPPORTED` until M3-8b | M3-7 | Files written by sqlite-mt pass SQLite's `PRAGMA integrity_check` and read back identically in SQLite; property tests against the reference model | FR-FMT-02, FR-FMT-06 |
| M3-8b | Writing index b-trees: SQLite's key comparison (type order, BINARY/NOCASE/RTRIM collations, DESC, the rowid last), insert and delete in index b-trees, and keeping every index of a table in step with its rows | M3-8 | Tables with indexes written by sqlite-mt pass `PRAGMA integrity_check`; index order matches SQLite for every collation; property tests | FR-FMT-02, FR-FMT-06 |
| M3-8c | Format hardening found by comparing with SQLite 3.55.0: cells shorter than 4 bytes padded to 4, as SQLite does; a record header larger than 98307 bytes is `CORRUPT`; serial types 10 and 11 read as NULL, as SQLite reads them; writes capped at SQLite's 1,000,000,000-byte value limit; page checks when reading (cell pointers up to usable size − 4, the freeblock chain, cells that overlap) | M3-8b | SQLite's `integrity_check` accepts files with the smallest cells; fuzz and corrupt-file tests for the new checks | FR-FMT-02, FR-FMT-06, FR-DUR-05 |
| M3-9 | WAL in SQLite's format: frames, salts, checksums, commit frames, group commit inside the commit critical section; acknowledge a commit only after sync | M3-8 | WAL files are accepted by SQLite; a commit is acknowledged only after its frames are durable | FR-DUR-01, FR-FMT-03 |
| M3-10 | Recovery: WAL replay on open, SQLite hot-journal rollback, crash and fault-injection tests | M3-9 | After a crash at any injected point, sqlite-mt and SQLite recover the same committed state; no partial or lost acknowledged commits | FR-DUR-02, FR-DUR-03, FR-FMT-03 |
| M3-11 | Checkpoint and WAL restart, keeping what open snapshots need; a manual checkpoint with SQLite's modes and frame counts, and an autocheckpoint threshold (ADR-0008) | M3-10 | Checkpoint under concurrent readers and writers; WAL restarts with new salts; the file reads correctly in SQLite after a checkpoint | FR-DUR-04 |
| M3-12a | Durable tables: a SQLite rowid table b-tree as the base of a `VersionedTable` (latest committed version on disk, older versions in memory chains seeded from the base, chains handed back to the base by GC), base writes before the commit timestamp, validation without false conflicts after a collection, rowid counters from `max(rowid)` and `sqlite_sequence` (kept up to date for AUTOINCREMENT) | M3-11 | Durable tables read what SQLite wrote and SQLite reads what they commit; old snapshots keep their rows; scans of base and chains match the in-memory table; readers run during commits | FR-TX-02, FR-FMT-01, FR-FMT-02 |
| M3-12b | Integration: commits through the WAL (appended in the commit critical section, published after the sync in CTS order, group commit), checkpoints serialized with commits, a database object opening durable tables, restart tests | M3-1, M3-12a | M2 concurrency and history tests pass on durable tables; data survives restart; the autocommit wait for visibility is tested through `Connection`; table ids stay unique within a transaction although SQLite reuses freed pages at once (`DROP` then `CREATE` in one transaction must not give the new table the old id: a fresh id or no reuse of a root page freed in the same transaction) | FR-TX-02, FR-DUR-01…04, FR-FMT-01…03 |
| M3-13 | Race audit before Gate M3 (asked for by the owner): every shared state of the transaction, storage and VFS layers and its guard reviewed, the races found fixed, each with a deterministic interleaving test (test points) and a mutant; threaded histories with garbage collection, checkpoints and failing commits running all along; crashes during concurrent I/O | M3-12b | Every race found is fixed and tested; the multithreaded tests run under TSan in CI | INV-01, INV-07, INV-08, FR-TX-02, FR-DUR-01…04 |
| M3-14 | Overlapped I/O on Windows (asked for by the owner before Gate M3): open files with `FILE_FLAG_OVERLAPPED`, one event per call, so reads, writes and syncs on one handle run at once (a synchronous handle runs one call at a time: WAL reads and appends wait for every fsync) | M3-13 | A read on a handle completes while a long sync of the same handle runs (Windows test); every VFS test and the durable-table tests pass; no change on POSIX | FR-DUR-01, NFR-PORT-01, NFR-PERF-01 |
| M3-15 | Conformance toolset, first layers ([ADR-0009](adr/0009-conformance-and-concurrency-test-toolset.md)): `tests/conformance/` with the CTest label and preset `conformance`; the pinned SQLite source tree fetched with a verified hash; the differential harness (sqlite-mt and SQLite on one workload: results, error classes, files both ways); every database file of SQLite's fuzz corpus and test tree opened by both engines, with a manifest; out-of-memory failure at the N-th allocation and failures stacked on recovery | M3-13 | Every corpus file gives SQLite's verdict (readable, CORRUPT, read-only) or has a manifest entry with a reason; no crash; pass and skip counts printed; the allocation-failure sweep keeps every database consistent | FR-FMT-01…06, FR-DUR-02, NFR-SEC-01 |
| M3-16 | Gate M3 gaps (from the gate review, asked for by the owner): a second sqlite-mt process is refused while a database is open, tested on Windows and POSIX through a child process of the test binary; a second open in the same process gets BUSY; after crashes of the whole `Database` (concurrent writers, automatic checkpoints, WAL restarts) SQLite recovers the WAL and finds whole commits, every acknowledged one, and the same rows as sqlite-mt | M3-15 | The three tests pass on every CI platform | FR-FMT-04, FR-DUR-01…03, FR-FMT-03 |

**Gate M3:** crash and fault injection pass with no partial or lost acknowledged commits; a second process and SQLite processes are rejected while the file is open; files round-trip with SQLite (`PRAGMA integrity_check`), and SQLite recovers our WAL after a crash.

## M4 — SQL MVP

Goal: the SQL subset of FR-SQL-01 on the transactions and storage of M2-M3, through the C ABI of FR-API-01, every result checked against the pinned SQLite. Refined from the M4 row below on 2026-12-20, approved by the owner, with these decisions: the C ABI uses its own prefix `sqlite_mt_` with SQLite-shaped functions and SQLite-compatible result codes (ADR-0010, M4-1); SQLite's `testfixture`, `threadtest3` and `speedtest1` move to M6-M7 (they need indexes, joins, aggregates and PRAGMAs; ADR-0009 amended), SLT stays in M4; `:memory:` is a database file on MemoryVfs (one code path); the M4 scalar functions are `abs`, `length`, `lower`, `upper`, `coalesce`, `ifnull`, `nullif`, `typeof`, `substr` and `round`.

| ID | Task | Depends on | Accept | Requirements |
|---|---|---|---|---|
| M4-1 | `docs/sql/spec.md`: the M4 SQL subset (grammar; value semantics: storage classes, affinity, comparison across types, integer overflow, division, concatenation, CAST; the M4 functions; limits; what is `UNSUPPORTED`) with references to sqlite.org; ADR-0010: the form of the C ABI; **owner approval before any SQL code** | M3 | The owner approves the spec and ADR-0010 | FR-SQL-01, FR-SQL-04, FR-API-01, CON-08 |
| M4-2 | Values and expressions: affinity on store, comparison and sorting (BINARY, NOCASE, RTRIM), text and number conversions, arithmetic (integer overflow to REAL), NULL logic, CAST, the M4 functions | M4-1 | Every rule checked against SQLite, with a table of cases; fuzzing | FR-SQL-01, FR-SQL-05 |
| M4-3 | Lexer and recursive-descent parser to an AST; limits on SQL length, nesting depth and parameters; a clear error outside the subset | M4-1 | Texts SQLite accepts or rejects are classified alike (or `UNSUPPORTED`); a fuzz target | FR-SQL-01, FR-SQL-04, NFR-SEC-01 |
| M4-4 | Catalog: `sqlite_schema` as a versioned table; table definitions (columns, declared types, affinity, the INTEGER PRIMARY KEY); every use of a table recorded as a read for validation (D22) | M4-1 | Schemas SQLite wrote read back; a concurrent DDL makes their users conflict | FR-TX-09, FR-FMT-01 |
| M4-5 | Transactional DDL: CREATE TABLE and DROP TABLE inside transactions (ADR-0001): catalog writes, schema cookie, root pages at commit, fresh table ids (DROP then CREATE in one transaction) | M4-4 | Files pass SQLite's integrity_check; a transaction that used a table conflicts with its DDL | FR-TX-09, FR-SQL-01 |
| M4-6 | Binder: name resolution, expression types, parameters `?` and `?NNN` | M4-2, M4-3, M4-4 | Errors of SQLite's class | FR-SQL-01, FR-SQL-02 |
| M4-7 | Planner and executor (ADR-0003): full scan, rowid range and point from WHERE, filter, projection, sort, LIMIT/OFFSET; INSERT (VALUES, SELECT), UPDATE, DELETE; every read through the transaction (validation); interruption between rows | M4-5, M4-6 | Results equal SQLite's in differential tests | FR-SQL-01, FR-TX-03, FR-TX-04 |
| M4-8 | Statements and connections (C++): prepare, bind, step, column, reset, finalize, the prepare tail; BEGIN, COMMIT, ROLLBACK; changes and last insert rowid of the committed attempt; autocommit retry; `txn_state`; `stmt_readonly` | M4-7 | The ADR-0008 cases | FR-SQL-02, FR-API-01, FR-TX-05 |
| M4-9 | Exclusive transactions (ADR-0008): the `BEGIN IMMEDIATE`/`EXCLUSIVE` token, its waits, the exclusive upgrade of DDL | M4-8 | Every item of ADR-0008's verification; histories with exclusive transactions | FR-API-01, FR-TX-09 |
| M4-10 | C ABI (FR-API-01) and C++ RAII facade (FR-API-02), in two parts (2026-12-22): M4-10a the C ABI with the per-file engine registry and the shared library, M4-10b the header-only C++ facade. Open flags, `:memory:`, URIs, `close_v2`, result codes as ADR-0008's table, `busy_timeout`, `limit`, `interrupt`, version | M4-8 | A test for every row of the result-code table; the header compiles as C | FR-API-01, FR-API-02 |
| M4-11 | In two parts (2026-12-22): M4-11a the SQL differential harness, `sqlite_mt_sqldiff` and the random SQL generator; M4-11b the SLT runner, its files and manifest. Differential SQL tool (ADR-0009 layers 1-2): one workload on both engines; an SLT runner over the subset with its manifest; a grammar-based random SQL generator | M4-7 | SLT pass and skip counts with reasons; generator runs in CI | FR-SQL-05 |
| M4-12 | SQL concurrency (ADR-0009 layer 4): SQL histories from many connections checked against SQLite in commit order; FR-TX-02 at the SQL level | M4-8, M4-11 | Pass under TSan in CI | FR-TX-01…05 |
| M4-13 | Gate M4 gaps (from the gate audit, 2026-12-22, owner's choice of scope), in three parts: M4-13a SQLITE_LIMIT_LENGTH during execution (values, records, column names, schema rows) and `max_result_buffer` on what a statement buffers; M4-13b tests: every construct outside the subset gives UNSUPPORTED, SQL histories with DDL and exclusive transactions, a transaction conflicting with DDL on its table at the SQL level, files written through SQL checked by SQLite, the differential gaps (`IS DISTINCT FROM`, `substring`, parameters and `LIMIT m, n` in the generator, extended result codes); M4-13c the compatibility matrix and the documents still describing M0-M2. Left for later with the owner's agreement: a fuzz target that executes SQL, and the memory of objects from rolled-back CREATEs | M4-12 | Each part's tests pass in CI; the matrix states M4 | NFR-SEC-02, FR-SQL-04, FR-SQL-05, FR-TX-09, FR-FMT-02 |
| M4-14 | Gate M4 review items the owner chose to close before the gate (2026-12-23): M4-14a memory growth (table objects of dropped tables and of creations that never commit released; old row versions collected as commits go); M4-14b a libFuzzer target that executes SQL through api::Session | M4-13 | Memory stays bounded in DDL loops and under repeated updates; the target runs in the CI fuzz job | FR-TX-08, NFR-SEC-01, NFR-SEC-02 |

**Gate M4:** differential tests for the supported subset; transactional SQL concurrency tests.

## M4.5 — C++ performance (before the Python driver)

Added by the owner on 2026-12-23: the part of M10 that M6 (indexes, joins) will not rewrite, done while the work is still in the C++ engine. Refined and approved on 2026-12-23: an own benchmark tool (no new dependency; Google Benchmark may still come for micro-benchmarks in M7), and published numbers measured on the development machine (Windows MSVC Release and WSL Linux clang Release) with the machine, versions and settings recorded; CI runs a short smoke only. Tasks 3-13 may be reordered or dropped by what the M4.5-2 profile shows.

| ID | Task | Depends on | Accept | Requirements |
|---|---|---|---|---|
| M4.5-1 | Benchmark harness `sqlite_mt_bench` (`bench/`): the same workloads through sqlite-mt's C ABI and SQLite 3.55.0's C API with matching settings (WAL, synchronous mode, page size): single-threaded inserts (one per transaction and batched), point reads, range reads, UPDATE, DELETE, sort with LIMIT, N concurrent writers (1/2/4/8 threads, disjoint and overlapping rows), reads under concurrent writes; warm-up, repetitions, median and p95; JSON and Markdown output; each run's results checked alike on both engines (row counts, final contents) | M4 | Both engines run every workload with the same results; a short CI run keeps the tool working | NFR-PERF-01, CON-10 |
| M4.5-2 | Baseline numbers and profile: full runs on the development machine; profiling of each workload (perf in WSL, the Visual Studio profiler on Windows); `docs/benchmarks/` with sqlite-mt against SQLite, the hot spots and a ranked list of optimisations | M4.5-1 | The ranked list, backed by the profile, approved by the owner before code changes | NFR-PERF-01 |
| M4.5-3 | Commit validation by a write log (ADR-0001's first candidate): an ordered log of the writes committed since the oldest snapshot; read ranges are intersected with it instead of re-scanned under the commit mutex; written keys validated from what the transaction saw, without reading the B-tree again (M4.5-2 profile: 28% of UPDATEs) | M4.5-2 | Every serializability check (M2 and M4-12 histories, TSan) passes, mutants caught; the gain measured on workloads with scans | FR-TX-04, NFR-PERF-01 |
| M4.5-4 | Less work under the commit mutex: validation and preparation outside it, only the commit timestamp and publication inside | M4.5-3 | ADR-0001 amended; interleaving tests and TSan; the gain measured with concurrent writers | FR-TX-02, NFR-PERF-01 |
| M4.5-5 | The WAL frame index by hash (as SQLite's) instead of an ordered map | M4.5-2 | WAL and recovery tests pass; the gain measured on reads under writes | NFR-PERF-01 |
| M4.5-6 | Decoding only the columns a statement uses | M4.5-2 | Differential tests unchanged; the gain measured on wide tables | NFR-PERF-01 |
| M4.5-6b | Stream descending rowid scans through the B-tree and MVCC cursor | M4.5-6 | Check early stopping with LIMIT, results against SQLite, snapshot visibility and conflicts at batch boundaries. Measure before and after. | FR-SQL-01, FR-TX-03, FR-TX-04, FR-TX-07, NFR-PERF-01, NFR-SEC-02 |
| M4.5-7 | A bounded cache of parsed schemas (it grows without bound today) | M4.5-2 | Memory bounded; no regression on DDL workloads | NFR-SEC-02 |
| M4.5-8 | An adaptive path for a single writer (owner, 2026-12-23): no separate single-threaded mode; when nothing committed since a transaction's snapshot its validation is skipped, and a commit alone in the group-commit queue writes and syncs the WAL itself without handing over to another thread; one sync per durable commit, as SQLite in WAL with synchronous=FULL. Its own commit | M4.5-2 | sqlite-mt at least at parity with SQLite for one writer thread; every serializability, history and TSan check passes, mutants caught | NFR-PERF-01 |

| M4.5-9 | A page checked and parsed once, when the pager caches it, not on every read (rank 1 of the M4.5-2 list) | M4.5-2 | Corrupt-page tests and the fuzzers still reject every damaged page; differential tests unchanged; the gain measured on reads, UPDATE and DELETE | NFR-PERF-01, NFR-SEC-02 |
| M4.5-10 | A leaf changed in place: one cell inserted, replaced or removed as SQLite's `insertCell`/`dropCell`, the page rebuilt only to split or defragment (rank 2) | M4.5-9 | Files pass SQLite's integrity_check and equal SQLite's contents in the file tests; the gain measured on the batched INSERT, UPDATE, DELETE and concurrent writers | NFR-PERF-01, CON-10 |
| M4.5-10b | Leaf space as SQLite allocates it (owner, 2026-12-23, before M4.5-3 after a new profile of UPDATE): a same-size replacement written over the old cell, freeblocks used before the gap (`pageFindSlot`, `allocateSpace`), the old cell removed before a larger replacement | M4.5-10 | Files pass SQLite's integrity_check; the gain measured on UPDATE | NFR-PERF-01, CON-10 |
| M4.5-11 | Windows: the hypothesis that WAL appends wait for the running `FlushFileBuffers` tested first; if it holds, the WAL grown in chunks as SQLite's `SQLITE_FCNTL_CHUNK_SIZE` (rank 3) | M4.5-2 | The experiment recorded either way; with the change, recovery and crash tests pass and Windows writers measured | NFR-PERF-01 |
| M4.5-12 | ORDER BY ... LIMIT k with a k-element heap (moved from M10, rank 7). Found done on 2026-12-23: the executor already keeps a heap of the LIMIT + OFFSET rows and computes no result for a row that would not be kept (M4-7, `SelectQuery`) | M4.5-2 | Done before M4.5; nothing to change | NFR-PERF-01 |
| M4.5-13 | A statement's binding kept while the schema does not change (rank 8) | M4.5-2 | A schema change still rebinds (DDL and history tests); the gain measured on short statements | NFR-PERF-01 |
| M4.5-14 | A page being written not checked in full on every read (owner, 2026-12-23): `Pager` marks only clean pages checked, so each row of a batched INSERT re-checks every page on its path | M4.5-10b | Damaged pages still refused (the fuzzers, corrupt-page tests); the gain measured on the batched INSERT | NFR-PERF-01, NFR-SEC-02 |
| M4.5-15 | The benchmark built without the engine's test sync points (owner, 2026-12-23): they are compiled in whenever the tests are (`SQLITE_MT_TEST_POINTS`), so published numbers include their cost (about 2% of a scan), which a user's Release build does not have | M4.5-14 | Published runs from a build without them; the difference measured | NFR-PERF-01 |

Order (owner, 2026-12-23, the ranked list of [docs/benchmarks](benchmarks/README.md#ranked-optimisations-approved-by-the-owner-2026-12-23)): M4.5-9, M4.5-10, M4.5-11, then M4.5-3 and M4.5-4 (validation without re-reading the B-tree: per written key, what the transaction saw), M4.5-8, M4.5-6 (with scans that do not copy every row), M4.5-12, M4.5-13, M4.5-5 (then readers under a writer profiled again), M4.5-7. The owner put M4.5-10b before M4.5-3 on 2026-12-23, after a profile of UPDATE on `main` showed the commit's re-reading of rows below 4% and the whole-page rebuild of full leaves at 45%. After a profile of concurrent writers (2026-12-23: the commit mutex held 70 to 95 us a commit and waited for 0 to 140 us, 4 to 8% of a transaction with 1 to 8 writers; the rest is the durable sync and the statement), the owner approved the order M4.5-6, M4.5-12, M4.5-14, M4.5-13, then M4.5-5 and M4.5-7, and deferred M4.5-3, M4.5-4 and M4.5-8: the commit's re-reading of rows is below 4% of an UPDATE, the mutex at most 8% of a writer's time, and one writer already at 0.92x to 0.96x SQLite with its commit syncing itself; they come back if a later profile shows them. The scan without batches of strings and compiled expressions stay in M10 (owner, 2026-12-23): M6 rewrites both. M4.5-15 (the benchmark without test points) follows M4.5-14.

**Gate M4.5:** the benchmark harness runs in CI with published results; each optimisation shows its measured gain and no correctness regression (the full test, conformance and history suites pass).
## M3–M10 (first plan; M3 and M4 are refined above)

| Milestone | First tasks | Gate (spec §12) |
|---|---|---|
| M3 Durable storage | Stable table ids (transactions order tables by address today; WAL records and the ADR-0001 lock order need a stable order); spec of the supported SQLite format 3 subset and WAL format + owner approval (ADR-0007); real VFS (Windows, POSIX) with SQLite's locking protocol; page and record codec (SQLite format 3); table and index B-trees; WAL in SQLite's format with group commit; recovery, including SQLite hot-journal rollback; checkpoint; pinned SQLite as a test oracle | Crash/fault injection passes; no partial commits or lost acknowledged commits; second process and SQLite processes rejected; files round-trip with SQLite (`PRAGMA integrity_check`), and SQLite recovers our WAL after a crash |
| M4 SQL MVP | Catalog read from `sqlite_schema` (schema of existing SQLite files); lexer/parser/AST; binder with affinity; planner; iterator executor; differential test tool (the ADR-0009 harness for SQL: an SLT runner with a manifest, SQL histories from many connections checked against SQLite in commit order; refined above); C ABI per FR-API-01 with the SQLite API equivalents and error codes of ADR-0008; exclusive transactions (`BEGIN IMMEDIATE`/`EXCLUSIVE`, ADR-0008) | Differential tests for the supported subset; transactional SQL concurrency tests |
| M4.5 C++ performance | See the section above: benchmarks against SQLite 3.55.0, then profiling-led optimisations of the commit path and storage | Benchmarks published; measured gains; no regression |
| M5 Python driver | Limited-API module; DB-API layer; GIL tests; wheels in CI (scikit-build-core and cibuildwheel, published to GitHub Releases, ADR-0006); CLI; `sqlite_errorcode`/`sqlite_errorname` on exceptions, `setlimit`/`getlimit`, named parameters, `complete_statement` (ADR-0008) | Python concurrency and lifetime tests; clean installs |
| M6 Django | SQL expansion; SQLite's TCL tests through a `testfixture` over the C ABI and a port of `threadtest3` (ADR-0009, moved from M4); indexes, constraints, savepoints, ALTER strategy; backend; migrate and ORM suites; user functions, aggregates and window functions (deterministic ones keep autocommit retry), progress handler and trace, `decltype`, named shared in-memory databases if Django needs them, the PRAGMAs Django needs (ADR-0008) | Django suite passes for 5.2 LTS, single process |
| M7 Scaling | Benchmarks vs SQLite WAL (the concurrent-writer benchmark and a port of `speedtest1`, ADR-0009); deterministic scheduler and soak runs of the conformance concurrency layer; latch sharding; group-commit tuning; parallel operators | Fair benchmarks published; no correctness regression |
| M8 Multi-process | Shared-memory or file-based coordination design (ADR), cross-process WAL and visibility; port of SQLite's `mptester` (ADR-0009) | Multi-process histories, crash/restart, multi-worker Django |
| M9 Release candidate | Backup, integrity check, hardening, release artifacts (no import/export tool: SQLite files are used directly, ADR-0007); snapshot backup, serialize/deserialize, blob I/O, snapshot API, split hooks (ADR-0008) | Published support matrix, reproducible builds, owner approval |
| M10 Performance | (The parts M6 will not rewrite moved to M4.5 on 2026-12-23: the benchmark harness, commit validation by a write log, less work under the commit mutex, the WAL index by hash, decoding only used columns, a bounded schema cache.) Profiling on M7's benchmarks first, then changes where it shows time goes, each measured before and after. Linear work made logarithmic: commit validation by intersecting read ranges with an ordered log of the writes committed since the snapshot, instead of re-scanning every range under the commit mutex (ADR-0001's first candidate); index access paths in the planner (equality, ranges, IN; `rowid IN (...)` as point reads), which also cut false conflicts; IN over many constants as a sorted set built once; an external sort for large results (ORDER BY ... LIMIT k with a k-element heap moved to M4.5-12); the catalog's indexes of a table without a full scan. Per-row cost: decoding only the columns a statement uses; expressions compiled once into a flat program instead of walking the tree for every row, with fewer copies of values; a prepared-statement cache, per-statement arenas, and a bounded cache of parsed schemas. Architecture (with M7): less work under the commit mutex (validation and preparation outside it, only the commit timestamp and publication inside); the WAL frame index looked up by hash as SQLite's. Comparison with SQLite: one set of workloads (single-threaded inserts, point and range reads, UPDATE and DELETE, sort with LIMIT, after `speedtest1`; concurrent writers on N threads; reads under concurrent writes; Django ORM operations after M6) run through sqlite-mt and SQLite 3.55.0 with matching settings (WAL, synchronous mode, page size), warm-up, repetitions, median and spread: in C++ through the C++ facade (and the C ABI) against SQLite's C API, and in Python through the `sqlite_mt` module against the standard `sqlite3`; charts of throughput against threads, latency percentiles, per-operation speed ratios, and each optimisation's effect; C++ next to Python shows the cost of the Python layer. CI builds the charts as artifacts without gating; published figures come from a fixed machine | Before/after figures and charts published for C++ and Python; every differential suite, fuzzer and TSan run stays green; no optimisation changes visible behaviour |

## Main risks

| Risk | Impact | Mitigation |
|---|---|---|
| Serializability bugs that only appear under rare interleavings | Silent data corruption | Deterministic interleavings, history checker, TSan, small validation logic reviewed against ADR-0001 |
| Range re-validation cost grows with scan sizes | Slow commits, long critical section | Measure in M2; switch to generation counters or precision locks per ADR-0001 "revisit when" |
| High abort rates on hot rows | Poor throughput vs SQLite for some workloads | Report abort rate honestly; consider SSI or locking for hot keys after M7 |
| Durability protocol mistakes | Lost acknowledged commits | File format spec before coding; crash injection at every boundary; no power-loss claims beyond tests |
| Django needs far more SQL than the MVP | M6 grows large | Drive SQL expansion by queries Django actually emits; keep the matrix honest |
| No local TSan or GCC/Clang | Slower feedback on races | CI required from M1; optional WSL |
| Scale of the project | Milestones take much longer than one session each | One PR per task; progress report after each; no claims beyond evidence |

## Traceability

Every requirement maps to tasks above; [`progress.md`](progress.md) adds the test names and CI evidence as tasks close.

| Requirement | Tasks |
|---|---|
| CON-01, CON-02 | M1-1, M1-2 |
| CON-03, CON-04, CON-05, CON-09, CON-12 | Architecture rules; checked in every review (reviewer checklist); M4 (C ABI), M5 (Python package) |
| CON-06 | ADR-0001; M2-3, M2-4, M2-7 |
| CON-07, CON-08 | M3 (file format spec, WAL) |
| CON-10 | Every PR (progress and matrix updates); M7 benchmarks |
| CON-11 | `progress.md` gate records |
| FR-TX-01 | M1-5, M2-3, M2-9 |
| FR-TX-02 | M2-5, M2-6 |
| FR-TX-03, FR-TX-07 | M2-2 (point reads), M2-4 (scans) |
| FR-TX-04 | M2-3, M2-4, M2-5, M2-7 |
| FR-TX-05, FR-TX-06 | M1-3, M2-3, M2-9; M3 (ambiguous commit outcome) |
| FR-TX-08 | M2-8, M2-8b |
| FR-TX-09 | ADR-0001 (versioned catalog); M4 |
| FR-TX-10 | M6 |
| FR-DUR-05 | M1-4, M3 |
| FR-DUR-06 | M1-7, M3 |
| FR-DUR-01…04, 07 | M3 |
| FR-DUR-08 | M8 |
| FR-FMT-01…06 | M3 (storage, WAL, locks, recovery), M4 (tables through the schema); ADR-0007 |
| FR-SQL-*, FR-API-* | M4 (FR-SQL-03: M6) |
| FR-PY-* | M5 |
| FR-DJ-01 | M6 |
| FR-DJ-02 | M3, M6 |
| NFR-PORT-01, NFR-REL-01 | M1-1, M1-2 |
| NFR-SEC-01 | M1-4 (codec fuzzing), M3, M4; [`threat-model.md`](threat-model.md) |
| NFR-SEC-02 | M1-3 (limits), M2-8, M4 |
| NFR-SEC-03 | M1-3 (`Status` messages carry no user data) |
| NFR-OBS-01 | M2-11 |
| NFR-PERF-01 | M7 |
| NFR-DEP-01 | M1-1 (`docs/dependencies.md`) |
