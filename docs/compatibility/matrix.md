# Compatibility matrix

**Status:** Baseline at M0. Nothing is implemented yet.
**Levels:** ✅ implemented and tested · 🟡 partial (limits listed) · ❌ unsupported (fails with a clear error) · ⏳ planned for the milestone shown.
**Reference versions (to pin at M4):** SQLite 3.x for differential tests, Python 3.11–3.14, Django 5.2 LTS.

## SQL

| Feature | Status | Milestone | Notes |
|---|---|---|---|
| CREATE TABLE / DROP TABLE | ⏳ | M4 | |
| INSERT / SELECT / UPDATE / DELETE | ⏳ | M4 | |
| WHERE, expressions, ORDER BY, LIMIT | ⏳ | M4 | |
| Bound parameters `?` | ⏳ | M4 | Named parameters `:name` at M5 |
| INTEGER, REAL, TEXT, BLOB, NULL with SQLite affinity rules | ⏳ | M4 | Requirements §5 item 1 |
| PRIMARY KEY | ⏳ | M4 | |
| BEGIN / COMMIT / ROLLBACK | ⏳ | M4 | BEGIN IMMEDIATE/EXCLUSIVE: semantics to define (no global writer lock exists) |
| Joins, aggregates, GROUP BY/HAVING, DISTINCT, OFFSET | ⏳ | M6 | |
| Secondary indexes, UNIQUE, NOT NULL, CHECK, FOREIGN KEY | ⏳ | M6 | |
| SAVEPOINT / RELEASE | ⏳ | M6 | |
| ALTER TABLE | ⏳ | M6 | Strategy driven by Django's schema editor |
| CTEs, window functions, triggers, UPSERT, views | ⏳ | M9+ | |
| `PRAGMA` | ❌ | — | Only pragmas the Python driver or Django need, each listed here when added |
| Extensions (FTS5, R*Tree, `load_extension`) | ❌ | — | Non-goal (spec §2) |

## Documented intentional differences

| Topic | SQLite | multisqlite | Reason |
|---|---|---|---|
| Concurrent writers | One writer at a time | Many; conflicts detected at commit | Product goal |
| Commit of an explicit transaction | Fails only on I/O, constraints, busy | May also fail with a conflict error; the caller retries. A lost uniqueness race is a constraint error | ADR-0001 |
| Rowid allocation | `max+1`, may reuse; `AUTOINCREMENT` never reuses, gaps only in some failure cases | Never reused (persisted counter), gaps after rollback; explicit rowids advance the counter | Requirements §5 item 3 |
| File format | SQLite format 3 | Own format; logical import/export tool | CON-08 |
| Multi-process write access | Supported | Second process rejected until M8 | Spec §5.5 |

Behaviour kept deliberately the same as SQLite: an open cursor keeps reading its snapshot after `commit()` (ADR-0001).

## Python DB-API

| Feature | Status | Milestone |
|---|---|---|
| `apilevel = "2.0"`, `threadsafety = 1`, `paramstyle = "qmark"` | ⏳ | M5 |
| `connect`, `Connection`, `Cursor`, `execute`, `executemany`, `fetch*`, `description`, `rowcount`, `lastrowid` | ⏳ | M5 |
| DB-API exception hierarchy, conflict/timeout codes | ⏳ | M5 |
| Context manager, `isolation_level`, `in_transaction` | ⏳ | M5 |
| `autocommit` attribute (Python 3.12 semantics) | ⏳ | M5 |
| `row_factory`, adapters/converters | ⏳ | M6 |

## Django

| Feature | Status | Milestone |
|---|---|---|
| Backend `multisqlite_django`, `migrate` from empty database | ⏳ | M6 |
| ORM CRUD, lookups, relations, aggregation | ⏳ | M6 |
| `transaction.atomic()`, savepoints | ⏳ | M6 |
| Multi-threaded single-process deployment | ⏳ | M6 |
| Multi-process deployment (gunicorn/uWSGI workers) | ❌ | M8 |

## Platforms

| Platform | Build | Tests | Wheels |
|---|---|---|---|
| Windows x64, MSVC | ⏳ M1 | ⏳ M1 | ⏳ M5 |
| Linux x64, GCC and Clang | ⏳ M1 | ⏳ M1 | ⏳ M5 |
| macOS ARM64, AppleClang | ⏳ M1 | ⏳ M1 | ⏳ M5 |
| Linux ARM64, Windows ARM64 | ⏳ when CI runners are available | | |
