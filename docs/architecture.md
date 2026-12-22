# Architecture

**Status:** Approved at the M0 review and kept current through M4. Decisions referenced here are recorded in [`adr/`](adr/). Code sketches are illustrative interfaces; the code is the reference where they differ.

## 1. Module map and dependency rules

```mermaid
flowchart TD
  PY[python/sqlite_mt: DB-API layer] --> EXT[bindings/python: limited-API module]
  DJ[python/sqlite_mt_django] --> PY
  EXT --> CAPI[api: C ABI + C++ façade]
  CAPI --> SQL[sql: lexer, parser, binder]
  SQL --> PLAN[planner]
  PLAN --> EXEC[executor]
  EXEC --> TX[transaction: MVCC + OCC]
  EXEC --> SCHED[scheduler: bounded pool]
  TX --> CAT[catalog]
  TX --> ST[storage: tables and indexes]
  TX --> WAL[wal + recovery]
  CAT --> SCH[schema: table and index definitions]
  ST --> SCH
  SCH -. lexer, parser, values .-> SQL
  ST --> BUF[buffer pool]
  BUF --> VFS[vfs: files, locks, sync]
  WAL --> VFS
  ALL[every module] -.-> CORE[core: Status, byte codec, limits, metrics]
```

Rules:

- Dependencies point downwards only. `core` depends on nothing but the standard library. No cycles; CMake targets enforce this by listing only allowed dependencies.
- Only `api` is public (`include/sqlite_mt/`). Everything else is internal and may change.
- The runtime (`src/`) never includes Python or Django headers (CON-04).
- Modules are created when a milestone needs them (spec §4.2). M1 creates `core`, `vfs` (skeleton), `storage` (in-memory) and the reference model; M2 adds `transaction` and `scheduler`. M4 adds `sql` (lexer, parser, values and functions) and `catalog` (table definitions and the versioned catalog; its lookups inside transactions are `transaction/catalog_lookup`, so that `catalog` depends on `storage`, `format` and `sql` only, never on `transaction`; everything builds as one library, so this rule is kept by review, not by CMake). Table and index definitions as SQLite derives them from their CREATE text are the module `schema` (namespace `schemadef`, `src/schema`): `table_schema` (columns, types, collations, the INTEGER PRIMARY KEY, the automatic indexes of PRIMARY KEY and UNIQUE in SQLite's numbering) and `index_schema`/`index_key` (an explicit index and its key resolved against a table). It sits below both `catalog` and `storage`, which read definitions through it, and depends only on `sql`'s lexer, parser and values, `core` and the standard library (never on `storage`, `catalog` or the binder). Those parts of `sql` depend only on `core` and `format`, so they are a layer below `storage` although the diagram draws `sql` at the top for its binder; `storage`'s classifier also uses the lexer directly, to read the first words of a table's text (VIRTUAL, TEMP). The binder (`sql/binder`, M4-6) names no table itself: its caller gives table definitions through a lookup (`transaction/bind_table` reads them from the catalog in the statement's transaction), so `sql` depends on neither `catalog` nor `transaction`. The planner and executor (`exec`, M4-7) sit above both: they evaluate bound statements (`exec/evaluator`), choose a rowid point or range from WHERE (`exec/planner`) and read and write rows through the statement's transaction (`exec/executor`). Sessions and prepared statements (`api/session`, M4-8) sit above `exec`: prepare and the prepare tail, binding, step, autocommit with its retries, explicit transactions and the change counters; the C ABI and C++ facade (M4-10) wrap them. The C ABI (`capi`, M4-10; ADR-0010) is the top layer: `include/sqlite_mt/sqlite_mt.h`, its handles over `api::Session` and `api::Statement`, SQLite's result codes (`capi/result_codes`, from a status's code and its `StatusDetail`), open flags and URI filenames (`capi/open_target`). The connections of one process to one file share one `Database`, found by the file's identity in `api/database_registry` (§6). The engine builds as the static library `sqlite_mt` (which contains the C ABI too) and the shared library `sqlite_mt_shared`, which exports exactly the `sqlite_mt_*` functions (a version script on ELF, an exported-symbols list on Mach-O, `dllexport` on Windows; checked by a CTest). The C++ facade (`include/sqlite_mt/sqlite_mt.hpp`, M4-10b, namespace `sqlite_mt::cxx`) is header-only over the C functions alone; its test links only the shared library, which proves it.

## 2. Error model

- Internal code returns `Status` or `Result<T>` (a small project type, since `std::expected` is C++23). `Status` carries a stable code and a short message without user data (NFR-SEC-03).
- Codes distinguish at least: `OK`, `CONFLICT`, `CONSTRAINT`, `BUSY_TIMEOUT`, `INTERRUPTED`, `SNAPSHOT_TOO_OLD`, `IO_ERROR`, `COMMIT_OUTCOME_UNKNOWN`, `CORRUPT`, `INCOMPATIBLE_FORMAT`, `UNSUPPORTED`, `LIMIT_EXCEEDED`, `MISUSE`, `NO_MEMORY`, `NOT_FOUND` (FR-TX-06).
- Exceptions are not used for control flow. `std::bad_alloc` and other exceptions from the standard library are caught at the C ABI boundary and converted to codes (CON-09).
- After `IO_ERROR` during commit or `COMMIT_OUTCOME_UNKNOWN`, the database enters a *read-only-until-reopen* state; it never reports success or rollback it cannot prove (spec §6.2).

## 3. Core interfaces (from M1–M2)

```cpp
// core: bounded, checked decoding of untrusted bytes (FR-DUR-05)
class ByteReader {
 public:
  ByteReader(const std::uint8_t* data, std::size_t size);
  Result<std::uint32_t> read_u32_le();
  Result<std::uint64_t> read_varint();
  Result<ByteView> read_bytes(std::size_t n);  // fails, never over-reads
};

// storage: one ordered table, latched internally; no transaction semantics
class VersionedTable {
 public:
  // Newest committed version with cts <= snapshot; copies the value out.
  Lookup get(const Key& k, Timestamp snapshot) const;
  // Visits at most one batch under the shared latch; returns the resume key.
  ScanResume scan_batch(const KeyRange& r, Timestamp snapshot, const ScanVisitor& v) const;
  // Validation (inside the commit critical section, shared latch):
  // newest accepted version as {ABSENT | TOMBSTONE | LIVE, cts}.
  VersionInfo newest_accepted(const Key& k) const;
  void scan_newest_accepted(const KeyRange& r, const VersionVisitor& v) const;
  // Exclusive latch; installation inside the commit critical section.
  void install(const WriteSet::TableWrites& w, Timestamp cts);
  // Bounded batches; horizon = min(registered snapshots ∪ {visible_ts}),
  // computed by the caller under the snapshot registry mutex. Driven by
  // TransactionManager::collect_garbage, which also applies the
  // long-reader limits (lag in commits, bytes held by old versions).
  CollectBatch collect(Timestamp horizon, std::optional<Key> resume_after,
                       std::size_t max_keys);
};

// transaction: lifecycle and OCC (ADR-0001)
class TransactionManager {
 public:
  std::unique_ptr<Transaction> begin(TxOptions opts);  // takes snapshot = visible_ts
  Status commit(Transaction& tx);  // validate, assign CTS, install, publish
  void rollback(Transaction& tx);  // drops private write set
};
```

## 4. Transaction lifecycle

```mermaid
stateDiagram-v2
  [*] --> Active: begin (snapshot = visible_ts)
  [*] --> WaitingForToken: BEGIN IMMEDIATE / EXCLUSIVE (ADR-0008)
  WaitingForToken --> Active: token held, all accepted commits visible, then snapshot
  WaitingForToken --> [*]: BUSY_TIMEOUT
  Active --> Active: read / scan / stage write
  Active --> Validating: commit
  Validating --> Active: writes, another transaction holds the token, BUSY_TIMEOUT (stays active, ADR-0008)
  Active --> Aborted: rollback / interrupt / error / SNAPSHOT_TOO_OLD
  Validating --> Aborted: validation fails (CONFLICT or CONSTRAINT)
  Validating --> Accepted: valid, CTS assigned, versions installed
  Accepted --> Committed: M2 publish (visible_ts = CTS), then acknowledge
  Accepted --> Durable: M3 WAL flushed
  Durable --> Committed: published in CTS order, then acknowledge
  Accepted --> OutcomeUnknown: M3 WAL I/O failure
  Committed --> [*]
  Aborted --> [*]
  OutcomeUnknown --> [*]: database read-only until reopen + recovery
```

- A connection owns at most one transaction (FR-TX-01). A transaction is used by one thread at a time; the connection enforces this with an atomic "in use" flag and returns `MISUSE` on concurrent entry.
- Only the commit critical section moves a transaction from `Validating` to `Accepted`.
- `commit()` returns success only in `Committed`, when `visible_ts ≥ CTS`; a durable but unpublished commit is not yet acknowledged.
- Statements and cursors hold their own snapshot registration until exhausted, reset or closed, and may outlive their transaction's commit (ADR-0001). A statement is used by one thread at a time, like its connection.
- Read-only transactions skip validation: `Active → Committed` directly (ADR-0001 explains why this stays serializable), unless they observed a key committed after their snapshot through a failed insert; then their reads are validated at commit.

## 5. Invariants

Each invariant names the test family that checks it ([`testing/strategy.md`](testing/strategy.md)).

| ID | Invariant | Checked by |
|---|---|---|
| INV-01 | A transaction never sees another transaction's uncommitted writes. | interleaving, history |
| INV-02 | All writes of one transaction, including index entries, become visible at the same `visible_ts` step. | interleaving, history |
| INV-03 | `commit_counter` and `visible_ts` only increase; `visible_ts ≤ commit_counter`. | unit, TSan |
| INV-04 | Every committed read-write transaction's reads equal the accepted state at its CTS. | history checker |
| INV-05 | A version is freed only when no registered snapshot, and no snapshot that could be taken now (`visible_ts`), can reach it. Taking a snapshot and registering it is atomic. | GC race test, stress, ASan |
| INV-06 | No latch is held across a user callback, an API return, or I/O inside the commit critical section (M2). Scans hold a latch for at most one batch of rows. | review checklist, TSan |
| INV-07 | Lock order: commit mutex → table latches by ascending id → buffer page latches (M3). Never the reverse. A DDL commit holds the catalog's latch (id 1, the lowest) while it marks a dropped table under that table's latch; `Database`'s `tables_mutex_`, the catalog's `roots_mutex_` and the schema cache's mutex are taken last, under any of these, and nothing waits for a latch or the commit mutex while holding them (M4-5). | review checklist, debug lock-order checker |
| INV-08 | (M3) WAL records of a commit are durable before the commit is published; it is acknowledged only after it is both durable and published. | crash injection |
| INV-09 | (M3) No page with uncommitted data is ever written to the main file. | crash injection |
| INV-10 | Every decoded length/offset is checked against the remaining buffer before use. | unit, fuzz |

## 6. Threading and scheduling

- One shared `Engine` per database file per process (`api/database_registry`, M4-10: the C ABI's connections share it; it closes with its last connection; an engine opened read-only is not reopened for writing while in use, such an open fails with `SQLITE_BUSY`). The registry is keyed by OS file identity (`FILE_ID_INFO` from `GetFileInformationByHandleEx` on Windows, which is unique on ReFS too; `st_dev` + `st_ino` on POSIX), not by path, so aliases share one engine (spec §5.2).
- Client threads execute their own transactions; the engine does not move user transactions to internal threads.
- The internal worker pool (M2 skeleton, used from M3 for group commit and from M7 for parallel operators) has a fixed configurable size. Tasks never block waiting for subtasks queued on the same pool; a waiting parent runs the subtask it waits for itself if it has not started (help-while-waiting), and blocks only on a subtask already running elsewhere, so an exhausted pool cannot deadlock (spec §5.2). M2: `ThreadPool` in `src/scheduler/`, FIFO queue with an optional bound (`LIMIT_EXCEEDED` when full), exceptions rethrown to the waiter.
- Interruption: each connection has an atomic cancel flag checked before every operation of a statement and between scan batches (M2; and between rows in the executor since M4-7); `interrupt()` from another thread sets it. It is cleared when a statement starts while no other statement of the session runs, so it affects only statements running at that time; an interrupted write takes back its own changes and, in an explicit transaction, rolls the transaction back (SQL spec §2.6), an interrupted read just stops.
- `timeout` (D23) bounds every wait the engine does on behalf of a statement: the process lock at open, latch acquisition, the total of internal autocommit retries including the wait for `visible_ts` (ADR-0001), and the waits for the exclusive-writer token: at `BEGIN IMMEDIATE`/`EXCLUSIVE` (with its wait for `visible_ts`) and at the commit of a transaction with writes while another transaction holds it (ADR-0008). When it expires the statement fails with `BUSY_TIMEOUT`. Conflicts of explicit transactions are returned immediately and do not wait.

## 7. Multi-process policy until M8

On open, the engine takes SQLite's exclusive lock on the database file itself: byte-range locks on SQLite's pending byte, reserved byte and shared range ([`file_format/spec.md`](file_format/spec.md) §11, ADR-0007), so another sqlite-mt process and any SQLite process are kept out (`File::lock_exclusive`, M3-5). `LockFileEx` on Windows; on POSIX, open-file-description locks `F_OFD_SETLK` where the system has them (Linux, current macOS), because classic `fcntl` locks belong to the process and are dropped when *any* descriptor of the file in the process is closed; elsewhere classic `fcntl` locks, with `OsVfs` deferring the close of other handles of a locked file, as SQLite does. If another process holds it, open fails with `BUSY_TIMEOUT` after the configured timeout. All engine file handles are opened non-inheritable (`O_CLOEXEC` on POSIX, no handle inheritance on Windows), so the lock is released by the OS when the owning process dies and recovery can proceed (FR-DUR-06). After `fork()`, the child still shares the parent's open file descriptions: it detects the PID change, refuses to use inherited handles, and its close path does no I/O at all (no unlock, unlink, WAL write or checkpoint), so finalisers in the child cannot disturb the parent.

## 8. Observability

Counters from M2 (`core/metrics.h`, owned by the `TransactionManager`; roadmap M2-11): transactions begun, read-write and read-only commits, rollbacks, failed commits by reason (`CONFLICT`, `CONSTRAINT`, `NO_MEMORY`, `SNAPSHOT_TOO_OLD`), reads failed with `SNAPSHOT_TOO_OLD`, autocommit retries, interrupts, busy timeouts, GC runs, versions reclaimed, registrations expired, total commit critical-section hold time (which contains validation), and read- and scan-set entries validated; the oldest active snapshot's age (in commits) is a gauge, `oldest_snapshot_lag()`, and GC reports the bytes held by old versions. Version chain length distributions and timing histograms come with the benchmarks (M7). Not in the C ABI yet; to be exposed through it (and through Python) later.
