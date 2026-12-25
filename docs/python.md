# Python: the `sqlio` package

`sqlio` is a DB-API 2.0 driver (PEP 249) written after CPython's `sqlite3`, so that `import sqlio as sqlite3` keeps an application working within the [SQL subset](sql/spec.md), and adds what `sqlite3` cannot have: several connections that write to one database at once. This page covers installing it, the transaction modes, concurrent writers and their conflicts, threads, the shell, and every difference from `sqlite3` (roadmap M5; [ADR-0004](adr/0004-python-bindings.md), [ADR-0006](adr/0006-python-packaging.md), [ADR-0008](adr/0008-sqlite-api-equivalents-and-exclusive-transactions.md)).

**Status: alpha.** Do not use it for data you cannot lose.

## Install

```
pip install sqlio
```

One wheel per platform serves CPython 3.11 to 3.14 (`cp311-abi3`): Windows x64, Linux x86_64 and aarch64 (manylinux, glibc 2.24+), macOS arm64 (11.0+) and x86_64 (10.15+). A tagged version publishes them on GitHub Releases and PyPI; until the first one is out, install from a checkout. Elsewhere pip builds the sdist, which needs a C++17 compiler (CMake is fetched if the machine has none new enough); from a checkout, `pip install .` does the same. Free-threaded CPython builds cannot load abi3 wheels and are not supported.

## Use

```python
import sqlio as sqlite3

con = sqlite3.connect("example.db")
con.execute("CREATE TABLE IF NOT EXISTS t(a INTEGER PRIMARY KEY, b TEXT)")
with con:  # commits, or rolls back on an exception
    con.executemany("INSERT INTO t(b) VALUES (?)", [("x",), ("y",)])
for row in con.execute("SELECT a, b FROM t WHERE b = :b", {"b": "x"}):
    print(row)
con.close()
```

Parameters are `?`, `?NNN`, `:name`, `@name` and `$name`, bound from a sequence or a mapping as `sqlite3` binds them. Values are `int` (64-bit), `float`, `str`, `bytes` and other buffer-protocol objects, and `None`, and whatever an adapter turns into one (`register_adapter`, `adapt`, `__conform__`; the default adapters for `datetime.date` and `datetime.datetime`, deprecated since Python 3.12, as in `sqlite3`); with `detect_types` (`PARSE_DECLTYPES`, `PARSE_COLNAMES`) a result column goes through the converter its declared type or `[type]` in its name chooses (`register_converter`); `Row` and `row_factory`, `text_factory`, `description`, `rowcount`, `lastrowid`, `executescript`, `interrupt`, `complete_statement`, `setlimit`/`getlimit` and the exception classes with `sqlite_errorcode` and `sqlite_errorname` behave as in `sqlite3` (CPython 3.14).

Each parameter is bound before the driver reads or adapts the next one. A BLOB is copied when bound, as `sqlite3` binds it, so a `bytearray` passed as a parameter stays free to change or grow at once, and an adapter can reuse a scratch buffer for successive BLOBs. A binding error stops later adapters from running. The Django schema editor formats adapted literals using only sqlio's adapter registry.

A user-defined function cannot close or reinitialize its own connection. An uncaught attempt fails the statement before an autocommit write is published, and the connection stays usable.

## Transactions

The same modes as `sqlite3`, on every supported Python (the `autocommit` argument is available on 3.11 too):

- **The default** (`isolation_level=""`, the legacy mode): a `BEGIN` is issued before the first INSERT, UPDATE or DELETE; `commit()` and `rollback()` end the transaction; DDL and SELECT outside a transaction run in autocommit.
- **`isolation_level=None`**: autocommit; the application writes `BEGIN`, `COMMIT` and `ROLLBACK` itself.
- **`autocommit=False`** (Python 3.12's semantics): a transaction is always open; `commit()` and `rollback()` end it and open the next. **`autocommit=True`**: autocommit, and `commit()` and `rollback()` do nothing.

## Concurrent writers and conflicts

In SQLite one connection writes at a time; the others wait for its lock and get `SQLITE_BUSY` after `timeout`. In sqlio, connections write to one database at once: each transaction works on its own snapshot, and its commit is checked against the commits made since it began (optimistic concurrency, [ADR-0001](adr/0001-concurrency-control.md)). Transactions that read and wrote different rows all commit. When one read or wrote rows that another committed meanwhile, the first to commit wins and the other's **commit fails**; a WHERE that is not on the rowid reads its whole table, so a concurrent write to any row of that table counts:

```
sqlio.OperationalError: serialization conflict; transaction rolled back
    e.sqlite_errorcode == sqlio.SQLITE_BUSY_SNAPSHOT  (517)
```

The transaction has been rolled back (`in_transaction` is false) and none of it was written. This is the code SQLite gives a WAL reader that cannot start writing, so retry loops written for SQLite apply: run the whole transaction again, reading again what it read. (Two transactions inserting the same rowid are different: the loser gets `IntegrityError`, a constraint error, as in SQLite.)

```python
import random
import time

import sqlio


def run_transaction(con, work, attempts=20):
    """Run work(con) in a transaction, again after a conflict."""
    for attempt in range(attempts):
        try:
            con.execute("BEGIN")
            work(con)
            con.execute("COMMIT")
            return
        except BaseException as e:
            if con.in_transaction:  # a conflict has rolled back already
                con.execute("ROLLBACK")
            retry = isinstance(e, sqlio.OperationalError) and e.sqlite_errorcode in (
                sqlio.SQLITE_BUSY_SNAPSHOT, sqlio.SQLITE_BUSY)
            if not retry:
                raise
            time.sleep(random.uniform(0, 0.0005 * 2 ** min(attempt, 10)))  # growing random pause
    raise TimeoutError("no commit after %d attempts" % attempts)


con = sqlio.connect("example.db", isolation_level=None)
run_transaction(con, lambda c: c.execute("UPDATE t SET b = b || '!' WHERE a = 1"))
```

The random, growing pause matters when many writers update the same few rows: retried at once, they keep meeting, and one can lose many times in a row.

- **Autocommit retries.** A statement run in autocommit (outside `BEGIN`: `isolation_level=None`, `autocommit=True`, or DDL and SELECT in the default mode) that conflicts is retried by the engine itself, a bounded number of times, unless it already delivered rows or ran a non-deterministic function; only then does the conflict reach the application. In the default mode, INSERT, UPDATE and DELETE run inside the implicit transaction, so their conflicts come from `commit()`.
- **`BEGIN IMMEDIATE`** (or `EXCLUSIVE`) starts an exclusive transaction that never conflicts: such transactions run one at a time, and other writers' commits wait while one runs (readers do not). Use it for a transaction that must not be retried, or for a row so hot that retries waste more than waiting.
- **`SQLITE_BUSY`** (an `OperationalError`) means a wait ran past `timeout` (5 seconds by default), as for an exclusive transaction holding the token; it is also what opening a file another process holds gives.
- A conflict at commit is a sqlio behaviour SQLite does not have: an application written for SQLite that never retries a `COMMIT` must be given a retry loop, or use `BEGIN IMMEDIATE`.

## Threads

`threadsafety = 1`: threads may share the module, not connections (`sqlite3` reports 3, serialized, with the SQLite of the usual CPython builds). A connection checks it is used by the thread that made it (`check_same_thread=True`, the default); with `check_same_thread=False` it may be used from several threads, and a call made while another thread is inside a call on the same connection waits for it, as in `sqlite3`. For concurrent writes, give each thread its own connection: the GIL is released while the engine runs a statement or a commit, so other Python threads run meanwhile.

An exception during a commit whose outcome is unknown (the WAL sync failed: `SQLITE_IOERR_FSYNC`) is never reported as a success; the connection then reports `SQLITE_IOERR` until the database is opened again, and the reopened file holds the whole transaction or none of it.

## The shell

`python -m sqlio [filename] [sql]` is a small SQL shell like CPython's `python -m sqlite3`: with an SQL argument it runs it in autocommit, prints the rows and exits (status 1 on an error); without one it reads statements interactively (`.help`, `.version`, `.quit`).

## Differences from `sqlite3`

| Topic | `sqlite3` | `sqlio` |
|---|---|---|
| SQL | All of SQLite | The [subset](sql/spec.md): one table per statement, no joins, subqueries, aggregates, indexes, constraints beyond the rowid, savepoints, ALTER or PRAGMA yet (M6); anything outside it fails with `OperationalError`, never approximated |
| Writers | One at a time; others wait, then `SQLITE_BUSY` | Many at once; a conflicting commit fails with `SQLITE_BUSY_SNAPSHOT` and is retried by the application (above) |
| `threadsafety` | 3 with the usual builds (connections may be shared) | 1 (threads may share the module, not connections; `check_same_thread=False` still works, calls waiting their turn) |
| Version attributes | `sqlite_version`, `sqlite_version_info` | `sqlio_version` (also `__version__`); no `sqlite_version` |
| User functions (`create_function`, `enable_callback_tracebacks`) | Supported | Supported (M6-2), as in CPython 3.14 (argument counts checked against the limit from 3.14, before by the engine; `func=None` registered as a function that fails when called; an `OverflowError` raised or returned is `DataError`, a `MemoryError` stays one); a function without `deterministic=True` stops an autocommit statement from being retried after a conflict, and is called for each row; a function may not use its own connection (it then fails), where `sqlite3` allows it |
| Aggregates, window functions, collations (`create_aggregate`, `create_window_function`, `create_collation`), `set_authorizer`, `set_progress_handler`, `set_trace_callback` | Supported | `create_aggregate` registers with the engine, hiding a function of its name and count (evaluated from M6-8b: until then a query calling it fails); window functions, progress handler and trace come in M6, collations and the authorizer have no milestone yet; the authorizer's `SQLITE_*` action constants are absent |
| `backup`, `iterdump`, `serialize`/`deserialize`, `blobopen`/`Blob` | Supported | Absent (backup, serialization and blob I/O in M9; `iterdump` has no milestone yet) |
| `load_extension`, `enable_load_extension`, `getconfig`/`setconfig` and the `SQLITE_DBCONFIG_*` constants | Supported | Absent; extensions are not provided |
| Error messages | Name the table, column or value | Fixed texts without names or values (the code and class are SQLite's) |
| Integers beyond 64 bits | `OverflowError` | The same |
| The same file and other processes | Shared by many connections and processes | Connections in one process share one engine; another process, sqlio's or SQLite's, gets `SQLITE_BUSY` while it is open (multi-process access in M8) |
| Files SQLite wrote | Everything | Read, except `WITHOUT ROWID` and `STRICT` tables, tables with generated columns and UTF-16 databases; written only within the subset; a file using features outside it opens read-only (the matrix's "Tables SQLite wrote" row, [compatibility matrix](compatibility/matrix.md)) |

The engine-level differences (rowids, DDL, reads of a dropped table, a SELECT across a ROLLBACK) are in the [compatibility matrix](compatibility/matrix.md#documented-intentional-differences) and the SQL spec §9.
