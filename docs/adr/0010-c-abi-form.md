# ADR-0010: The form of the C ABI — its own `sqlite_mt_` prefix, SQLite-shaped functions and SQLite's result codes

**Status:** Accepted (2026-12-20, project owner; M4-1). **Requirements:** FR-API-01, FR-API-02, CON-04, CON-09, NFR-SEC-03. **Builds on:** [ADR-0008](0008-sqlite-api-equivalents-and-exclusive-transactions.md) (which SQLite API families get equivalents, and the result-code table).

## Context

FR-API-01 asks for a stable C ABI with opaque handles; ADR-0008 lists the SQLite C API families that need equivalents in M4 and maps sqlite-mt's codes to SQLite's. The Python module (M5) and any C client sit on this ABI. What remains open is its form: names, handles, codes, strings, memory, threads and versioning.

## Options considered

**A. The `sqlite3_*` names themselves (a drop-in library).** Applications could relink without changes. But the library would present itself as SQLite: it would clash with a real SQLite in the same process (the Python interpreter loads one for its own `sqlite3` module), and it would have to match hundreds of functions and their exact behaviour, which ADR-0008 decided against.

**B. An API of its own design (for example a single `execute` with callbacks).** Freedom to fit MVCC better, but every client, starting with the Python driver, would need a new mental model, and SQLite's documentation could no longer explain it.

**C. Its own prefix, SQLite's shapes and codes.** `sqlite_mt_open_v2`, `sqlite_mt_prepare_v2`, `sqlite_mt_step`, `sqlite_mt_column_int64`, ... behave like their SQLite namesakes where ADR-0008 says they do, and return SQLite's numeric result codes under the names `SQLITE_MT_OK`, `SQLITE_MT_BUSY`, .... Clients written against SQLite map one to one; nothing clashes with a real SQLite.

## Decision

Option C.

### Names and headers

- Every public symbol starts with `sqlite_mt_`; every macro with `SQLITE_MT_`. One public C header, `include/sqlite_mt/sqlite_mt.h`, valid C99 and C++17, with `extern "C"`. The C++ RAII facade (FR-API-02) is a separate header-only layer, `include/sqlite_mt/sqlite_mt.hpp`, over the C functions only.
- Functions take SQLite's name after the prefix and SQLite's parameters where the behaviour is the same (`sqlite_mt_open_v2(filename, &db, flags, vfs_name)`; `vfs_name` must be NULL in M4). Where ADR-0008 changes the behaviour (conflicts, `txn_state`, exclusive transactions) the name stays and the header documents the difference.
- The functions of M4 are ADR-0008's M4 list, the statement functions it presumes, and three of SQLite's basic functions (plain `close`, `errstr`, `free`): `open_v2`, `close`, `close_v2`, `prepare_v2` (with the tail), `bind_*` (null, int64, double, text, blob, zeroblob is not in M4), `bind_parameter_count`, `clear_bindings`, `step`, `reset`, `finalize`, `column_count`, `column_type`, `column_name`, `column_int64`, `column_double`, `column_text`, `column_blob`, `column_bytes`, `changes64`, `total_changes64`, `last_insert_rowid`, `get_autocommit`, `txn_state`, `db_readonly`, `stmt_readonly`, `busy_timeout`, `limit`, `errcode`, `extended_errcode`, `errmsg`, `errstr`, `interrupt`, `is_interrupted`, `libversion`, `libversion_number`, `sourceid`, `extended_result_codes`, `free`.

### Handles

- `sqlite_mt_db*` and `sqlite_mt_stmt*` are opaque (`typedef struct sqlite_mt_db sqlite_mt_db;`). A statement belongs to one connection.
- `close` fails with `SQLITE_MT_BUSY` while statements of the connection are not finalized; `close_v2` defers the close until the last one is finalized (ADR-0008). Using a handle after it was closed or finalized is undefined, as in SQLite; debug builds detect it where they can and return `SQLITE_MT_MISUSE`.

### Result codes

- The values are SQLite's: `SQLITE_MT_OK` 0, `SQLITE_MT_ERROR` 1, `SQLITE_MT_BUSY` 5, ..., `SQLITE_MT_ROW` 100, `SQLITE_MT_DONE` 101, and SQLite's extended codes (`SQLITE_MT_BUSY_SNAPSHOT` = 5 | 2 << 8, `SQLITE_MT_CONSTRAINT_PRIMARYKEY`, ...). A client may compare them with SQLite's constants.
- Each sqlite-mt `StatusCode` maps to them as ADR-0008's table says (completed in M4-1 with `SQLITE_ERROR`, `SQLITE_MISMATCH` and `SQLITE_FULL`, each a new sqlite-mt status, and `SQLITE_CONSTRAINT_ROWID` under the existing `CONSTRAINT`).
- As in SQLite (`errMask`), the functions' return values and `errcode` give the primary code (`SQLITE_MT_BUSY`, not `SQLITE_MT_BUSY_SNAPSHOT`) unless the connection was opened with `SQLITE_MT_OPEN_EXRESCODE` or `sqlite_mt_extended_result_codes(db, 1)` was called (both added to the M4 list); then both give the extended code. `extended_errcode` always gives the extended code. A retry loop that compares with `SQLITE_BUSY` works by default; with extended codes on it must compare `rc & 0xff`, as with SQLite. The extended I/O codes for `IO_ERROR` and `COMMIT_OUTCOME_UNKNOWN` are chosen in M4-10 and listed in the header: the outcome-unknown case must be distinguishable by the extended code. M4-10 chose (project owner, 2026-12-22) plain `SQLITE_MT_IOERR` (10) for `IO_ERROR` and `SQLITE_MT_IOERR_FSYNC` (10 | 4 << 8) for `COMMIT_OUTCOME_UNKNOWN`: the commit was written and not made durable, which is what SQLite's fsync code means; both values are SQLite's, so they cannot collide with a later SQLite code.
- `errmsg` is the message of the last failed call on the connection (UTF-8, valid until the next call on it), never containing user data beyond what SQLite's messages contain (NFR-SEC-03). `errstr` gives SQLite's generic text for a code.

### Strings, values and memory

- All text is UTF-8; there are no UTF-16 variants (ADR-0008). Lengths are `int` where SQLite uses `int` and checked against the limits.
- `bind_text` and `bind_blob` take SQLite's destructor argument: `SQLITE_MT_STATIC`, `SQLITE_MT_TRANSIENT` (copied) or a function called when the value is no longer needed.
- Pointers returned by `column_text` and `column_blob` stay valid until the next `step`, `reset` or `finalize` of the statement, or a `column_*` call that converts the same column, as in SQLite.
- Memory the library returns to the caller is freed with `sqlite_mt_free`. Every allocation failure becomes `SQLITE_MT_NOMEM`; no C++ exception crosses the ABI (CON-09).

### Threads

- A connection is used by one thread at a time; a second thread entering while another is inside gets `SQLITE_MT_MISUSE` (the `Connection` guard of M2). Different connections, in any threads, run at the same time; that is the point of sqlite-mt. `interrupt` may be called from any thread.
- There is no global initialisation call; the library is ready when loaded.

### Versions and stability

- `sqlite_mt_libversion` and `sqlite_mt_libversion_number` give sqlite-mt's own version (`include/sqlite_mt/version.h`); `sqlite_mt_sourceid` its source identifier. The SQLite version the behaviour follows (3.55.0) is documented, not reported as the library's version.
- Until 1.0 the ABI may change between minor versions; each change is listed in the release notes. Symbols are exported explicitly (visibility hidden by default; `__declspec(dllexport)` on Windows), so internal symbols never leak.

### The C++ facade (M4-10b)

Decided by the project owner on 2026-12-22: `include/sqlite_mt/sqlite_mt.hpp`, namespace `sqlite_mt::cxx` (the engine's own `sqlite_mt::Connection` and `sqlite_mt::Database` are internal). `Connection`, `Statement` and `Transaction` are movable RAII owners of the C handles (a connection opens with extended result codes on and closes with `close_v2`, so statements may outlive it). Failures throw `cxx::Error` (a `std::runtime_error` with `code()` and `extended_code()`); `try_step`, `try_exec` and `try_commit` return the code instead and never throw, for retry loops; destructors never throw. A `Transaction` holds the connection's handle, so the `Connection` object may move; it rolls back at destruction only while it is open. `bind` takes every integer type as an INTEGER (unsigned values above `INT64_MAX` throw `SQLITE_MT_TOOBIG`), `bool` as 0 or 1, floating types as REAL; character types do not bind. Exceptions stay on the C++ side of the ABI. A test target compiles the header as C++20 without the engine's build definitions.

## Consequences

- The Python driver (M5) can follow CPython's `sqlite3` module for the functions it shares with this ABI; the others CPython uses (user functions, authorizer, progress handler, trace, blob I/O, backup, serialize, `column_decltype`, `complete_statement`) come with the milestones ADR-0008 gives them.
- A process can load sqlite-mt next to a real SQLite.
- The numeric codes of SQLite become part of sqlite-mt's ABI, so their meaning cannot drift: the mapping table is tested row by row (ADR-0008).
- Functions SQLite has but this ABI lacks are simply absent, never stubs that pretend to work.

## Verification

- A C test program (compiled as C) uses every function of the M4 list.
- Every row of ADR-0008's code table has a test that provokes the status and checks `errcode` and `extended_errcode`.
- A check that the shared library exports only `sqlite_mt_*` symbols.
- Thread tests: two connections in two threads; one connection entered from two threads gets `SQLITE_MT_MISUSE`; `interrupt` from another thread.

## Revisit when

- A client needs a drop-in `sqlite3_*` library: a separate shim library could then map `sqlite3_*` to `sqlite_mt_*` without changing this ABI.
- 1.0: the ABI is frozen and versioned.
