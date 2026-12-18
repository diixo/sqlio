# Project specification: Multithreaded SQLite-compatible embedded database

**Document:** Product requirements + software architecture + SDLC execution brief  
**Status:** Proposed initial baseline (v0.1)  
**Implementation language:** ISO C++17 (strict maximum)  
**Target consumers:** C/C++, Python applications, and Django  
**Working project identifier:** `multisqlite` (placeholder; final product/package name TBD)

## 1. Mission

Build a new, open-source-ready, embedded relational database engine in C++17, inspired by SQLite3, that retains SQLite's deployment simplicity and familiar SQL/Python interfaces while enabling genuinely concurrent write transactions and, later, parallel execution of individual SQL queries.

The engine must be a native library loaded into the host application, not a separately running database server. Python applications must be able to install a package and operate the new database through a familiar `sqlite3`-like interface. Django integration is a planned deliverable, not an afterthought.

Do not implement this as a Python wrapper around stock SQLite, a pool of SQLite connections, an async façade, or a queue that serializes every complete write transaction. These designs do not solve the primary architectural problem.

Stock SQLite already supports multiple readers and reader/writer overlap in WAL mode. Its standard write path permits only one writer at a time. The primary objective of this project is to remove this whole-database writer limitation during transaction execution without sacrificing correctness.

### 1.1 Compatibility policy (proposed; owner may revise)

| Layer | Requirement |
|---|---|
| Deployment | Embedded, zero separate server, local persistent storage |
| C++ | Native C++17 engine and public API |
| SQL | Implement an explicitly tested subset of SQLite SQL first; expand incrementally |
| Python | PEP 249 (DB-API 2.0) driver plus selected `sqlite3` behaviors; aim for drop-in *source-level* migration for common use cases |
| Django | A dedicated third-party database backend, exercised against pinned Django versions |
| Native API | Project-owned stable C ABI; SQLite-compatible C symbols/ABI are a later optional compatibility project |
| Database files | A new, documented, versioned and platform-neutral file format; SQLite binary file compatibility is not required initially |
| Existing SQLite data | Provide a logical import/export or migration tool; never open a SQLite-format file for writing as though it were the new format |

The default Python import is a separate package (e.g. `import multisqlite as sqlite3`). Do not overwrite or monkey-patch the standard-library `sqlite3` module, replace its native extension inside an installed CPython distribution, or advertise complete drop-in compatibility before tests prove it. A true replacement for CPython's SQLite library is an optional later deliverable requiring much more C API and behavioral compatibility.

### 1.2 Success criteria

- Two or more independent transactions can perform actual inserts/updates on non-conflicting records in the same database and table concurrently.
- Concurrent readers see a consistent state, including while writers execute and commit.
- Conflicting changes are detected and handled explicitly; no lost updates, dirty reads, silent constraint violations or partial commits.
- Committed transactions survive crash/recovery under the documented durability assumptions.
- A Python program can use multiple independent connections concurrently, with native work executing outside the CPython GIL.
- A Django project can progressively migrate from SQLite by changing its backend configuration, subject to the published compatibility matrix.
- The same closed/checkpointed database file can be read by compatible engine versions on supported OS/CPU combinations.
- Benchmark comparisons against SQLite report equivalent durability, workload, hardware and measured results. Performance gains are goals, not assumed facts.

## 2. Scope and engineering principles

### MUST

- Use standard C++17 for first-party native runtime, bindings and tests; never require C++20/23 features.
- Build with CMake; disable compiler-specific language extensions in portable core code.
- Support Windows, Linux and macOS; target x86-64 and ARM64 where build/test environments are available.
- Prefer small, independent modules with explicit contracts, ownership and invariants.
- Use RAII, smart pointers, explicit error handling, precise resource lifetimes and documented lock ordering.
- Use a portable, bounded and checked binary decoder; treat all DB/WAL file bytes and SQL text as untrusted input.
- Include automated correctness, concurrency, crash, compatibility and performance tests.
- Fail explicitly for unsupported syntax, capabilities or file formats; do not silently approximate semantics.
- Do not claim production readiness, full SQL compatibility or thread-safety before the corresponding acceptance gates are met.
- Keep the runtime independent of Python and Django.

### SHOULD

- Minimize runtime dependencies; pin and document required third-party code and licenses.
- Support prepared statements, bound parameters, predictable error codes and stable public interfaces.
- Keep memory usage bounded by configurable cache and transaction limits.
- Add meaningful observability with transaction, lock, WAL, cache and query metrics.
- Favor a simple correct implementation before lock-free optimization.

### Initial non-goals

- Full SQLite C ABI, on-disk binary compatibility or complete SQLite grammar at MVP.
- Distributed storage, replication, remote SQL servers, network filesystems and cloud clustering.
- Mandatory lock-free or wait-free implementation.
- Mandatory GPU acceleration, extensions such as FTS5/R*Tree, or maximum possible performance at the first milestone.
- Full production multi-process Django support at the single-process MVP milestone.

## 3. Technology baseline

| Concern | Selection |
|---|---|
| Standard | C++17 |
| Build | CMake + CTest |
| Compilers | GCC, Clang, MSVC |
| Threading | `std::thread`, `std::mutex`, `std::shared_mutex`, `std::atomic`, `std::condition_variable` |
| Resource management | RAII, `std::unique_ptr`, `std::shared_ptr` only when shared ownership is required |
| Memory | Standard allocators and `std::pmr` if beneficial |
| Binary views | Project-owned bounded byte view or compatible reviewed C++17 dependency |
| Bindings | pybind11 (compatible pinned release) or CPython C API; decide in ADR |
| Tests | CTest + GoogleTest or equivalent |
| Benchmarks | Google Benchmark and Python end-to-end harnesses |
| Python packaging | pyproject.toml + CMake build backend + platform wheels; source distribution where practical |
| CI | Cross-platform matrix, sanitizer jobs where supported |

CMake baseline:

```cmake
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
```

Set `cxx_std_17` on relevant targets as well. Check pinned dependencies for C++17 support. Do not silently use newer features (e.g. `std::jthread`, `std::span`, standard semaphores/barriers, or language coroutines). Implement required substitutes using C++17 primitives. Native asynchronous file I/O, file locks and durability operations belong behind OS abstractions, not in presumed portable STL facilities.

## 4. Architecture

```mermaid
flowchart TD
  APP[C and C++ applications]
  PY[Python DB-API driver]
  DJ[Django ORM / database backend] --> PY
  PY --> BIND[Native Python bindings]
  APP --> API[Public engine API / C ABI]
  BIND --> API
  API --> SQL[SQL tokenizer / parser / binder]
  SQL --> PLAN[Query planner / optimizer]
  PLAN --> EXEC[Query executor]
  EXEC --> TX[Transaction manager / MVCC / OCC]
  EXEC --> POOL[Bounded executor thread pool]
  TX --> ST[Concurrent storage engine / indexes]
  TX --> WAL[WAL / commit coordinator / recovery]
  ST --> CACHE[Buffer pool]
  CACHE --> VFS[Platform abstraction / VFS]
  WAL --> VFS
  VFS --> FILE[Database / WAL / lock files]
```

### 4.1 Subsystems

| Module | Responsibility |
|---|---|
| API | Database, connection, statement, result, transaction and error contracts |
| Catalog | Tables, columns, indexes, constraints and schema versions |
| SQL | Lexer, parser, AST, identifier handling, binding and type semantics |
| Planner | Logical/physical operators, access path and index selection |
| Executor | Statement execution, operators, bounded parallel tasks |
| Transactions | Snapshot timestamps, read/write sets, conflict validation, savepoints, lifecycle |
| Storage | Rows/versions, slotted pages or equivalent, B+Tree, index access |
| Buffer manager | Cache, pinning, eviction, dirty pages, memory limits |
| WAL | Redo log, batch commit, checkpoint, replay, checksums |
| VFS | File handles, positional I/O, locking, synchronization, directory durability where applicable |
| Scheduler | Bounded worker pool, task scheduling, cancellation, backpressure |
| Python | Native bindings, DB-API adapter, distribution |
| Django | Backend features, SQL adaptation, schema editor, introspection |
| Observability | Timings, counters, diagnostic messages and compatibility/version reporting |

Avoid circular dependencies. Define how transaction manager, storage and WAL coordinate atomic publication through interfaces before implementing persistence. Use separate model/metadata locks and short-duration page/index latches; a page latch is not a transaction lock.

### 4.2 Source layout (proposed)

```text
multisqlite/
  CMakeLists.txt
  README.md
  LICENSE                       # owner approval required
  include/multisqlite/           # stable public headers
  src/
    api/
    catalog/
    sql/
    planner/
    executor/
    transaction/
    storage/
    index/
    buffer/
    wal/
    recovery/
    vfs/
    scheduler/
    diagnostics/
  bindings/python/
  python/
    pyproject.toml
    multisqlite/
    multisqlite_django/
  tools/
    cli/
    import_export/
  tests/
    unit/
    integration/
    concurrency/
    crash_recovery/
    differential/
    python/
    django/
    fixtures/
  benchmarks/
  docs/
    architecture/
    adr/
    compatibility/
    file_format/
    testing/
  .github/workflows/
```

Do not create elaborate empty modules just to match this tree; instantiate components when needed and keep each stage buildable.

## 5. Concurrency and isolation (central requirement)

### 5.1 Three distinct kinds of concurrency

1. **Connection-level concurrency:** independent client threads use independent connections to the same database.
2. **Transaction-level concurrency:** multiple writers prepare real changes to different records concurrently; readers access stable snapshots.
3. **Intra-query parallelism:** a single query distributes independent scanning/aggregation/join work across worker threads (later milestone).

A system that only parallelizes SELECT queries or funnels all writes through one transaction-execution thread has not implemented the central requirement.

### 5.2 Initial threading contract: one process, many connections

- A database instance owns shared engine state for all connections to the same file within one process.
- Normalize file identity robustly using OS file identity, not only path strings; prevent duplicate in-process engines for aliases.
- Multiple application threads can use separate connections safely. A connection has at most one active transaction; sharing it concurrently is not supported initially.
- Statements/cursors have explicit thread and lifetime constraints.
- Do not create an unbounded OS thread per statement. A fixed-size or configurable bounded worker pool handles internal tasks.
- Worker tasks must not deadlock by waiting for subtasks on an exhausted pool; specify scheduling policy.
- Cache and index locks must not become a whole-database lock spanning complete write transactions.
- Brief serialization of final commit ordering, validation/publication and physical WAL append is allowed. Group commit is a valid design. Such serialization does not justify serializing the actual transaction execution.

### 5.3 Proposed concurrency control: MVCC + optimistic validation (OCC)

Use logically immutable versions of records, snapshot identifiers, a per-transaction read set and write set, and short-lived synchronization to protect physical structures. Multiple writers stage changes independently. Readers never observe uncommitted changes from other transactions.

**Correctness target:** serializable committed transactions in the compatible default mode (not merely snapshot isolation). The implementation must avoid write skew, phantom anomalies, lost updates and uniqueness races.

For the initial design use conservative validation: detect changes to read rows, absent-key lookups and scanned predicates/ranges. It is acceptable to use table/index/range generation counters to detect phantoms conservatively, at the cost of false conflicts; refine granularity only after correctness tests pass. Do not validate write sets alone and claim serializability. Read-only transactions may use a stable committed snapshot. Document exactly which histories are permitted and where the serialization point lies.

For an early key-value prototype, a simple serialized commit validation/publication mechanism and private write sets are acceptable; prove genuine concurrent execution and later refine the storage/index path. Do not confuse serial commit with single-writer transactions.

Example expected workflow:

1. T1 and T2 start independently and obtain snapshots.
2. T1 stages an update of row A; T2 stages an update of row B.
3. Both execute in overlapping intervals.
4. Commit coordinator validates both in a defined total order, including staged versions of earlier accepted commits in the same group.
5. Valid commits get ordered commit identifiers and durable log records.
6. Committed visibility advances only after the required WAL synchronization and safe publication.
7. A conflicting transaction fails with an explicit conflict result and requires documented rollback/retry behavior.

### 5.4 Required invariants and edge cases

- Atomic visibility for all changes in one transaction, including secondary indexes and constraints.
- Read-your-own-writes inside a transaction.
- No dirty reads, lost updates or partial committed visibility.
- Enforce PRIMARY KEY/UNIQUE, NOT NULL and supported CHECK/FOREIGN KEY constraints at correct logical times under concurrency.
- Record modifications, secondary-index changes, key allocation and constraint checks are coordinated in the same transaction.
- Schema changes require a defined schema-version and exclusion policy. Prefer transactional DDL or explicitly state if unavailable.
- Old versions may be reclaimed only after no active reader can access them; bound long-running-reader effects via documented limits/backpressure.
- Page/index reclamation must not cause use-after-free if a concurrent reader holds a pin/reference.
- Define lock order, lock lifetime, cancellation, deadlock avoidance, fairness and timeout behavior.
- Conflicts, timeout, cancellation, I/O failure and ambiguous commit outcome are distinct conditions.
- Never auto-replay a user transaction with external side effects. Retry only explicitly safe work; offer bounded backoff guidance.

### 5.5 Multi-process access: required for broader SQLite/Django parity

Django deployments often use multiple worker **processes**, not just threads. Thread mutexes do not synchronize such processes.

Initial release: use a documented native OS-backed exclusive ownership/lock protocol to reject access from another process to the same database files. Do not permit independent, unsynchronized caches/log writers. Guard against inherited state after `fork()`; require fresh connections/initialization and invalidate inherited handles. Recover after the owning process exits/crashes once ownership is safely acquired.

Later milestone: design, test and document inter-process file identity, shared transaction visibility, commit ordering, WAL coordination, cache coherence, crash cleanup, and inter-process synchronization or equivalent safe mechanism. No required daemon. Only enable simultaneous access across processes after passing multi-process crash and consistency tests. Until then, explicitly label multi-process Django deployments unsupported for a shared writable database.

## 6. Storage, durability and file format

### 6.1 Proposed physical design

- A versioned single main database file plus WAL and optional lock/shared-memory sidecar files.
- Start with a simple correct ordered/key-value engine, then introduce page-based B+Tree (initial suggested page size 4 KiB; choose after design review).
- Store record versions and key/index metadata explicitly; define version-chain layout, index visibility and garbage collection.
- Implement pin/unpin and bounded buffering; start with conservative locking and add sharding only when safe.
- Define a catalog root, page allocation/free-space metadata and schema generation.
- Never persist raw C++ object layout, process pointers, `size_t`, native padding or platform-dependent struct dumps.
- Specify byte order, fixed-width IDs, UTF-8 encoding, page types, lengths, checksums and format version; validate every offset/length and allocation request.
- Incompatible magic/version or corrupt metadata must fail safely; no destructive automatic conversion.

### 6.2 WAL, commit protocol and recovery

Design a redo-only WAL with committed-only propagation (no-steal policy for uncommitted pages), or choose a formally justified alternative with undo/recovery in an ADR. Persist sufficient metadata to replay changes to data, indexes, allocator and catalog atomically. Define log record framing, transaction IDs, order/LSNs, checksums, commit boundaries and idempotent application. Address torn pages using a specified recovery mechanism (e.g. full-page images with validated publication/checkpoint protocol), not just checksum detection.

Required rules:

- Write-ahead rule: necessary WAL records must be durable before corresponding persistent pages are written.
- Validate and assign commit order consistently; coordinate WAL append, durable synchronization, publication and acknowledgement so readers cannot observe a partial commit.
- A successful durable commit is acknowledged only after the required WAL flush succeeds. Group commit may amortize flush latency without weakening this guarantee.
- If an I/O failure makes the result uncertain, do not claim rollback or successful commit; enter an appropriate safe state and require recovery/reopen as needed.
- Recovery must verify integrity and replay only complete committed transactions. Define treatment of incomplete trailing records versus corruption in a committed prefix; never silently truncate committed corruption.
- Checkpoint must make the required pages and metadata durable before removing or recycling recoverable WAL content.
- Preserve versions required by active readers; coordinate checkpoint and version reclamation.
- Handle short reads/writes, interrupted calls, disk-full, file permission errors, torn writes and simulated crashes at every persistence boundary.
- Define platform-specific file and metadata/directory synchronization where required. Document filesystem and hardware assumptions and do not claim arbitrary power-loss protection based only on stream flush or process-kill tests.

Default released mode must be durable. Any relaxed durability benchmark mode must be explicit, separately labeled, and never used to claim an equivalent-durability speedup.

File transfer: use a clean close/checkpoint or a supported backup/snapshot mechanism. Never instruct users to copy only the main file during active writes when committed state may still be in the WAL.

## 7. SQL and compatibility roadmap

Build an explicit compatibility matrix with levels: implemented-and-tested / partial / unsupported. Pin the reference SQLite version(s) when testing.

| Stage | Required features |
|---|---|
| SQL MVP | CREATE TABLE, DROP TABLE, INSERT, SELECT, UPDATE, DELETE; WHERE, basic expressions, parameters, ORDER BY, LIMIT; INTEGER, REAL, TEXT, BLOB, NULL; primary-key constraints; BEGIN, COMMIT, ROLLBACK |
| ORM baseline | Joins, aliases, aggregates, GROUP BY/HAVING, common expressions, DISTINCT, OFFSET, secondary indexes, UNIQUE/NOT NULL/CHECK, foreign keys, transactional savepoints, schema introspection |
| Django readiness | SQL and DDL emitted by pinned ORM versions, required functions/collations, safe ALTER TABLE strategies, auto-PK/lastrowid or RETURNING, parameter conventions, transaction/autocommit and migration semantics |
| Expansion | Advanced subqueries, CTEs, window functions, triggers, UPSERT, views and additional SQLite-compatible features according to tests |

Features in an earlier stage may be moved if an actual ORM-generated query requires them. Unsupported features must raise clear errors.

SQLite's type affinities/dynamic typing, comparison rules, NULL logic, rowid/auto-ID semantics, integer overflow, date/time storage, identifier quoting, collation, constraint behavior and query errors are important compatibility topics. Define the supported behavior explicitly; never infer conformance from successful parsing. SQL injection prevention requires real value binding rather than string interpolation.

The initial SQL engine may reuse properly licensed SQLite source components if the owner approves provenance and an ADR proves their dependencies can be isolated. Otherwise implement independent C++17 components. Do not compile stock SQLite as the runtime storage/transaction engine and present it as the replacement. SQLite may be linked into separately built test/import tools as a reference only.

## 8. Public API and Python

### 8.1 Native API

Define opaque C ABI handles (database/connection/statement); native C++ façade may wrap them using RAII or share private implementation. Specify open/close, prepare, typed value bind, step/execute, result inspection, transaction begin/commit/rollback, error retrieval, interruption and version functions.

- Do not allow C++ exceptions or STL types to cross a C ABI boundary.
- Document ownership, thread affinity, lifetime of buffers and result values, error-code stability and ABI/versioning.
- No use-after-close, invalid handle reuse or unchecked native pointer exposure.

### 8.2 Python public interface

Example desired interface (illustrative, not code that exists today):

```python
import multisqlite as sqlite3

conn = sqlite3.connect("app.multidb", timeout=5.0)
try:
    conn.execute(
        "CREATE TABLE IF NOT EXISTS users "
        "(id INTEGER PRIMARY KEY, name TEXT NOT NULL)"
    )
    conn.execute("INSERT INTO users (name) VALUES (?)", ("Alice",))
    conn.commit()
    rows = conn.execute("SELECT id, name FROM users ORDER BY id").fetchall()
finally:
    conn.close()
```

Implement PEP 249 baseline: module globals (`apilevel`, `threadsafety`, `paramstyle`), connect, Connection, Cursor, execute, executemany, fetchone/fetchmany/fetchall, close, commit, rollback, description, rowcount, exceptions. Support qmark parameters first and named parameters for SQLite migration where needed. Specify SQLite-like behavior for `lastrowid`, context-manager transaction handling, `autocommit`/legacy transaction control, `in_transaction`, row factory and converters/adapters as compatibility expands. Do not report a DB-API threadsafety level higher than tested; level 1 is appropriate for the initial independent-connections contract.

Python wrapper constraints:

- Release the CPython GIL during blocking I/O and CPU-heavy native operations; reacquire it before Python object access, callback invocation and Python exception creation.
- Convert/pin input safely before releasing the GIL, and ensure native database/connection objects remain alive while operations are active.
- Map native errors consistently to DB-API exceptions (e.g. IntegrityError, OperationalError, ProgrammingError) and expose machine-readable conflict/timeout/status codes.
- Distinguish cancellation and uncertain durability outcomes; no misleading success.
- Avoid relying on CPython-specific behavior without documenting supported versions/builds; free-threaded Python requires separate testing.
- Build wheels for supported OS, architecture and Python ABI combinations. A `.pyd` on Windows and extension `.so` on typical Unix builds may bundle or link the appropriate native engine.
- Provide import and install tests on clean environments. No mandatory manual compilation by Python end users for supported wheel targets.

### 8.3 Concurrency acceptance example

Launch independent threads, each opening its own connection to the same fresh database file. Synchronize start so their transactions overlap. Each performs a transaction updating a different pre-created row; check all commits and verify final values. Use explicit error collection and bounded timeouts. Repeat for same-row conflicts, unique keys, predicate conflicts and mixed reader/writer workloads. Instrument real transaction execution intervals (not only API entry times) to prove actual concurrency. Run the same scenarios in C++ and Python.

## 9. Django integration

Create a separate backend module, e.g. `multisqlite_django`, implementing the required Django backend interfaces. Do not reuse the stock SQLite backend unchanged unless a documented compatibility analysis and tests show it is safe.

Target configuration example:

```python
DATABASES = {
    "default": {
        "ENGINE": "multisqlite_django",
        "NAME": BASE_DIR / "db.multidb",
        "OPTIONS": {"timeout": 5.0},
    },
}
```

Implement DatabaseWrapper, DatabaseFeatures, DatabaseOperations, DatabaseIntrospection, DatabaseSchemaEditor, creation/test database hooks and other interfaces required by pinned Django versions. Handle Django's parameter conventions safely (including translation of Django placeholders to native binding without replacing literals). Advertise only supported features. Specify savepoint, autocommit, atomic block, transaction error, schema migration and constraint semantics.

Acceptance suite:

- `manage.py migrate` from an empty database, including Django built-in apps and a representative application.
- ORM create/read/update/delete, bulk operations, lookups, relationships, joins and aggregations.
- `transaction.atomic()`, nested savepoints, rollback and error handling.
- Unique/foreign-key constraints and ID generation under concurrent writes.
- Tests of the supported single-process multi-threaded deployment configuration.
- Test multi-process deployment only after its dedicated gate; before that, verify a second worker process is rejected rather than corrupting shared state.

Pin a supported Django release/LTS and Python versions based on the actual environment at implementation time; document the tested matrix instead of assuming every version works.

## 10. Security, reliability and operational constraints

- All input parsing and disk-page reading must be bounds-checked; fuzz SQL, file headers, pages and WAL.
- No automatic extension loading, arbitrary native code execution, or privileged access in the MVP.
- Make resource limits explicit: max SQL size, bind count, blob/page size, memory, transactions/snapshots, workers and result buffering.
- Ensure no secrets or unbounded user-supplied SQL are emitted in logs by default.
- Implement safe failure for corrupt databases, lock contention, incompatible versions, out-of-memory and failed synchronization.
- Implement diagnostic integrity checking and backup/export before promoting the database for persistent application use.

## 11. Verification strategy and performance benchmarks

### Correctness gates

- Unit tests for byte codec, checksums, data types, page codec, index ordering, transaction state machine, WAL framing and error mapping.
- Property tests: randomized insert/update/delete/index operations against a reference in-memory model, with invariant checks.
- Deterministic concurrency interleavings: same-key updates, independent writers, readers of old snapshots, range/absent-key phantoms, write skew, uniqueness races, deadlock/cancellation, version reclamation.
- History-based verification: small randomized concurrent committed histories checked against possible serial executions (including read results and constraints).
- Crash/fault injection at each log write, sync, page write, checkpoint publication and WAL truncation/recycling boundary. Distinguish acknowledged commits from in-flight commits. Check re-open, recovery, indexes, catalog and atomicity.
- Differential testing against a pinned stock SQLite database for the declared shared **semantic subset**. Do not require identical behavior for documented intentional concurrency/format differences. Compare unordered results as multisets unless ORDER BY defines ordering.
- ASan/UBSan and TSan where supported; separate sanitizer builds. Stress tests, long-running memory/resource leak tests and fuzzers.
- Cross-platform CI, format round-trips across at least two OS/CPU targets when available, and wheel install tests.
- Python DB-API and Django integration suites.

### Benchmark design

Baseline: stock SQLite in WAL mode (and any other relevant baseline separately labeled), same hardware, data volume/schema, SQL semantics, number of indexes, transaction batch size, busy/retry policy, cache warmness, and comparable acknowledged durability.

Measure at 1, 2, 4, 8, 16 and optionally 32 client connections (bounded by available hardware):
- disjoint-row inserts and updates in the same table;
- contended-key updates and uniqueness conflicts;
- mixed read/write and read-only indexed queries;
- long scans/aggregates; later intra-query parallelism;
- repeated transaction batches and group-commit behavior.

Report **successful committed** throughput (not attempted operations), p50/p95/p99 latency, abort/retry rate, maximum memory/cache usage, CPU utilization, WAL/checkpoint statistics and disk sync counts. Publish commands, configurations, seed, versions, raw results and hardware. Report scaling both relative to the engine's own single-thread run and to SQLite. Do not conceal weak workloads or compare relaxed durability against fully durable SQLite.

Suggested research KPI: useful throughput scaling on disjoint writes with 4–8 physical-core workers without a material single-thread regression. Numeric targets must be established after a fair baseline; do not promise an arbitrary speedup.

## 12. SDLC roadmap with acceptance gates

Each stage must produce runnable code, a repeatable build, tests, updated documentation, tracked limitations and a short results report. Do not start the next stage until the preceding gate passes or an explicit owner-approved waiver is recorded.

| Milestone | Scope | Acceptance gate |
|---|---|---|
| M0 — Discovery | Requirements, architecture, trade-off study, compatibility matrix, build/toolchain plan, ADRs, threat/invariant model | Owner approves compatibility scope and staged process model; no hidden unresolved critical assumptions |
| M1 — Core | CMake, errors, byte codec, VFS skeleton, thread primitives, in-memory ordered KV, reference model | Strict C++17 build; deterministic unit tests; resource/lifetime checks |
| M2 — Concurrent transactions | In-memory MVCC, read/write tracking, serializable OCC, conflict policy, bounded scheduling | Concurrent disjoint writes proven; conflict/phantom/write-skew tests and history checks pass |
| M3 — Durable storage | File format, page storage/index, WAL, recovery, checkpoint, native OS locks, one-process enforcement | Crash/fault injection tests pass; no partial commits or acknowledged commit loss under stated model; second process safely rejected |
| M4 — SQL MVP | Catalog, lexer/parser/binder, basic SQL/DDL/DML, prepared statements | Supported SQL differential tests and transactional SQL concurrency tests pass |
| M5 — Python driver | Native bindings, DB-API, CLI and packaging | Python concurrency and GIL/lifetime tests; clean installs on tested platforms; documented unsupported behaviors |
| M6 — Django/ORM | SQL expansion, indexes/constraints/DDL/savepoints, backend, migration and ORM tests | Django integration suite passes for pinned versions in documented deployment model |
| M7 — Scaling | Planner improvements, sharded cache/index latches, group commit tuning, parallel query operators | Fair measured benchmarks, race/fault regression gates; no correctness regression |
| M8 — Multi-process | Shared database concurrency across same-host independent processes, safe crash recovery and coordination | Multi-process histories, worker exit/restart, file locks, recovery and multi-worker Django tests |
| M9 — Release candidate | Compatibility expansion, export/import/backup, diagnostics, hardening, CI and release artifacts | Published support matrix, reproducible builds, test evidence, known limitations and owner approval |

These are engineering milestones, not delivery dates. Persistence, synchronization and SQL architecture interact: revisit prior choices via ADRs if measured evidence requires changes. Prefer vertical end-to-end slices over implementing every feature simultaneously.

## 13. Instructions to the AI SDLC agent (Claude / other coding agents)

You are the technical lead and implementation agent for this project. Treat this document as the initial requirements baseline, not evidence that any code already exists.

**First response — planning only:**

1. Restate the product goal and list hard constraints versus proposed decisions.
2. Inspect the repository, toolchain and applicable project instructions if a repository is provided. If empty, say so.
3. Identify ambiguous or conflicting requirements and important design risks, especially SQLite compatibility, transaction isolation, WAL correctness and multi-process Django support.
4. Compare at least two viable approaches for concurrency/storage and for SQL component reuse vs independent implementation. Explain trade-offs and recommend one.
5. Draft the M0 architecture, transaction state machine, persistence/visibility invariants, module interfaces, testing plan and compatibility matrix.
6. Produce a dependency-aware backlog with milestone IDs, acceptance tests, risks and expected deliverables.
7. Request explicit project-owner approval for the initial architecture and unresolved scope decisions before writing implementation code. Do not wait on irrelevant minor naming choices; mark defaults and assumptions.

**After approval — iterative engineering workflow:**

1. Work on one milestone or small reviewable vertical slice at a time.
2. For each task, state expected behavior and tests, then implement the smallest complete change.
3. Run real build and tests; report commands, exit results, actual failures, fixes and any environment restrictions. Never invent passing results.
4. Use code review checklists: correctness, concurrency, memory safety, persistence, compatibility, portability, test adequacy.
5. Keep decisions and deviations in ADRs. Request approval before changing mandatory C++17, embedded deployment, isolation target, compatibility policy, file format or release scope.
6. Maintain traceability from each requirement to code and tests. Do not count TODOs, empty stubs or mocked critical functionality as completed features.
7. Measure performance only with reproducible tests and disclose setup; optimize only after correctness gates pass.
8. End each iteration with a concise progress report and next tasks; do not claim the entire engine is done from a successful toy example.

Suggested persistent SDLC documents (create as M0 outputs):

- `docs/requirements.md` — approved functional and non-functional requirements.
- `docs/architecture.md` — module boundaries, data flow, invariants and contracts.
- `docs/adr/` — numbered architectural decisions and rationale.
- `docs/compatibility/matrix.md` — SQL/API/Python/Django/format support.
- `docs/file_format/spec.md` — versioned physical format and recovery protocol before persistence coding.
- `docs/testing/strategy.md` — acceptance, fault, differential and performance tests.
- `docs/roadmap.md` and `docs/progress.md` — backlog, acceptance links, actual status and known limitations.

## 14. Decisions to confirm with the project owner

The specification uses the following proposed defaults to avoid silent assumptions:

| Decision | Proposed default |
|---|---|
| Product/API name | Working name `multisqlite`; final naming and availability check later |
| Source strategy | New C++17 core; optional reuse of isolated licensed parser/reference components only by approval |
| Physical compatibility | New file format; provide logical SQLite migration |
| Python compatibility | Separate DB-API driver, `import multisqlite as sqlite3`; no stdlib replacement |
| Concurrency scope | Threaded multi-writer core first, multi-process compatibility as explicit later gate |
| Isolation | Serializable default via conservative MVCC/OCC validation |
| Platform order | Linux first for development if useful; do not release support claims before Windows/macOS CI |
| License | Unselected; propose permissive open-source license for owner review after provenance review |
| Django target | Select and pin supported LTS/release and Python versions during M0 |

If the owner requires exact SQLite binary file compatibility, exact SQLite C ABI compatibility or simultaneous access from multiple Django worker processes from day one, reassess estimates and architecture before implementation. These are materially larger commitments, not simple configuration flags.

## 15. Reference materials

Consult current official materials and pin the relevant reference versions during implementation:

- SQLite architecture: https://www.sqlite.org/arch.html
- SQLite WAL and writer constraints: https://www.sqlite.org/wal.html
- SQLite isolation: https://www.sqlite.org/isolation.html
- SQLite SQL language: https://www.sqlite.org/lang.html
- SQLite file format: https://www.sqlite.org/fileformat2.html
- SQLite typing: https://www.sqlite.org/datatype3.html
- Python sqlite3 API: https://docs.python.org/3/library/sqlite3.html
- Python DB-API 2.0 (PEP 249): https://peps.python.org/pep-0249/
- Django database documentation: https://docs.djangoproject.com/en/stable/ref/databases/
- Python binary extension packaging: https://packaging.python.org/en/latest/guides/packaging-binary-extensions/
- C++ concurrency facilities: https://en.cppreference.com/w/cpp/thread.html

References are for behavioral/architectural research and test design, not an instruction to copy third-party code or imply any endorsement.

---

**Initial execution instruction:** Begin with milestone M0 only. Produce the architecture and task decomposition, list the design decisions requiring owner approval, and wait for approval before implementation. The overriding objective is a correct, portable C++17 embedded relational engine with real concurrent write execution and a native Python/Django integration path.
