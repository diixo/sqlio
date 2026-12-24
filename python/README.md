# sqlio

An embedded SQL database engine in C++17 whose defining goal is **concurrent write transactions** on one database, with committed transactions serializable and durable, and a DB-API 2.0 driver modelled on CPython's `sqlite3`:

```python
import sqlio as sqlite3

con = sqlite3.connect("example.db")
con.execute("CREATE TABLE IF NOT EXISTS t(a INTEGER PRIMARY KEY, b TEXT)")
with con:
    con.execute("INSERT INTO t(b) VALUES (?)", ("hello",))
print(con.execute("SELECT a, b FROM t").fetchall())
con.close()
```

and a shell, `python -m sqlio [filename] [sql]`, like `python -m sqlite3`.

**Status: alpha.** It runs a single-table SQL subset (CREATE/DROP TABLE, INSERT, SELECT, UPDATE, DELETE, transactions); anything else is refused with an error rather than approximated. Do not use it for data you cannot lose.

- Databases are stored in SQLite format 3 with SQLite's WAL, and sqlio's files open in SQLite. Files created by SQLite open too, but only what the subset covers can be written: INSERT and UPDATE are refused on tables with indexes, `NOT NULL` columns besides the rowid or `CHECK` constraints, and an INSERT that leaves out a column with a `DEFAULT`; a file using features outside the subset (`WITHOUT ROWID`, `STRICT`, views, triggers, virtual tables, generated columns, UTF-16 and others) opens read-only as a whole. See the compatibility matrix. While sqlio has a file open, SQLite gets `SQLITE_BUSY` on it.
- Two writers to the same database can commit at once. When transactions conflict, one of them fails with `SQLITE_BUSY_SNAPSHOT` (an `OperationalError`) and is retried by the application, as with SQLite.
- One `cp311-abi3` wheel per platform serves CPython 3.11 to 3.14: Windows x64, Linux (manylinux_2_28) x86_64 and aarch64, macOS arm64 (11.0+) and x86_64 (10.15+). Other platforms build from the sdist with a C++17 compiler (CMake is fetched when the machine has none new enough).

sqlio is an independent project. It is not affiliated with, sponsored by or endorsed by the SQLite project or its authors, and it does not contain or run SQLite code.

Source, documentation, the supported SQL subset and the differences from `sqlite3`: <https://github.com/diixo/sqlio>
