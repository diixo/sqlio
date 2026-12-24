"""Exceptions by ADR-0008's error-code table (roadmap M5-4).

One test per row of the table: the engine status, the SQLite result code
the C ABI reports for it (sqlite_errorcode), that code's name
(sqlite_errorname, as CPython 3.11+), and the DB-API class CPython's util.c
gives the code. A row the Python API cannot provoke (an I/O failure, an
expired snapshot, misuse of the C ABI, no memory) is checked through the
layer's mapping of the code instead.
"""

import os
import sqlite3
import threading
import time

import pytest

import sqlio
from sqlio import _sqlio, dbapi2


def raises(cls, code, name, fn, *args):
    with pytest.raises(cls) as info:
        fn(*args)
    assert type(info.value) is cls
    assert info.value.sqlite_errorcode == code
    assert info.value.sqlite_errorname == name
    return info.value


def mapped(code):
    native = _sqlio.Error("message")
    native.sqlite_errorcode = code
    return dbapi2._db_error(native)


@pytest.fixture
def path(tmp_path):
    return str(tmp_path / "t.db")


@pytest.fixture
def table(path):
    con = sqlio.connect(path)
    con.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, v)")
    con.execute("INSERT INTO t VALUES (1, 'x')")
    con.commit()
    yield con
    con.close()


# --- The table's rows ---------------------------------------------------------------

def test_conflict_is_busy_snapshot(table, path):
    other = sqlio.connect(path)
    table.execute("UPDATE t SET v = 'a' WHERE id = 1")
    other.execute("UPDATE t SET v = 'b' WHERE id = 1")
    table.commit()
    raises(sqlio.OperationalError, 517, "SQLITE_BUSY_SNAPSHOT", other.commit)
    other.close()


def test_busy_timeout_is_busy(table, path):
    table.execute("BEGIN IMMEDIATE")  # the exclusive writer (ADR-0008)
    other = sqlio.connect(path, timeout=0)
    other.execute("INSERT INTO t VALUES (2, 'y')")
    raises(sqlio.OperationalError, 5, "SQLITE_BUSY", other.commit)
    other.rollback()
    table.rollback()
    other.close()


def test_snapshot_too_old_is_abort(table, path):
    # A transaction's snapshot no longer has a table another connection
    # dropped after it began (the long-reader limit expires one too).
    table.isolation_level = None
    table.execute("BEGIN")
    assert table.execute("SELECT v FROM t").fetchall() == [("x",)]
    other = sqlio.connect(path, isolation_level=None)
    other.execute("DROP TABLE t")
    exc = raises(sqlio.OperationalError, 4, "SQLITE_ABORT", table.execute, "SELECT v FROM t")
    assert str(exc) == "the table was dropped by a later commit"  # its cause, not the long-reader limit
    table.execute("ROLLBACK")
    other.close()


def test_constraints_are_integrity_errors(table):
    raises(sqlio.IntegrityError, 1555, "SQLITE_CONSTRAINT_PRIMARYKEY",
           table.execute, "INSERT INTO t VALUES (1, 'again')")
    table.execute("CREATE TABLE r(v)")
    table.execute("INSERT INTO r(rowid, v) VALUES (7, 1)")
    raises(sqlio.IntegrityError, 2579, "SQLITE_CONSTRAINT_ROWID",
           table.execute, "INSERT INTO r(rowid, v) VALUES (7, 2)")


def test_mismatch_is_an_integrity_error(table):
    # CPython's util.c maps SQLITE_MISMATCH with the constraint codes.
    raises(sqlio.IntegrityError, 20, "SQLITE_MISMATCH",
           table.execute, "INSERT INTO t(id) VALUES ('not an integer')")


def test_errors_are_operational(table):
    raises(sqlio.OperationalError, 1, "SQLITE_ERROR", table.execute, "SELEC 1")
    raises(sqlio.OperationalError, 1, "SQLITE_ERROR", table.execute, "SELECT * FROM missing")
    raises(sqlio.OperationalError, 1, "SQLITE_ERROR", table.execute, "SELECT abs(1, 2)")


def test_full_when_no_rowid_is_left(table):
    # With AUTOINCREMENT, FULL as soon as the largest rowid is taken; without
    # it, random free rowids first, as SQLite (M5-6).
    table.execute("CREATE TABLE r(id INTEGER PRIMARY KEY AUTOINCREMENT, v)")
    table.execute("INSERT INTO r VALUES (9223372036854775807, 1)")
    raises(sqlio.OperationalError, 13, "SQLITE_FULL", table.execute, "INSERT INTO r(v) VALUES (2)")
    table.execute("CREATE TABLE p(v)")
    table.execute("INSERT INTO p(rowid, v) VALUES (9223372036854775807, 1)")
    assert table.execute("INSERT INTO p(v) VALUES (2)").rowcount == 1
    assert 1 <= table.execute("SELECT rowid FROM p WHERE v = 2").fetchone()[0] <= 2**62


def test_interrupted():
    con = sqlio.connect(":memory:", check_same_thread=False, isolation_level=None)
    con.execute("CREATE TABLE t(a)")
    con.execute("BEGIN")
    con.executemany("INSERT INTO t VALUES (?)", ((i,) for i in range(100_000)))
    con.execute("COMMIT")
    caught = []

    def work():
        try:
            con.execute("INSERT INTO t SELECT a FROM t")
        except sqlio.Error as e:
            caught.append(e)

    thread = threading.Thread(target=work)
    thread.start()
    try:
        deadline = time.monotonic() + 30
        while thread.is_alive() and time.monotonic() < deadline:
            con.interrupt()
            thread.join(0.01)
        assert not thread.is_alive(), "the statement did not stop"
    finally:
        thread.join(60)
        con.close()
    assert len(caught) == 1, "finished before an interrupt reached it"
    assert type(caught[0]) is sqlio.OperationalError
    assert (caught[0].sqlite_errorcode, caught[0].sqlite_errorname) == (9, "SQLITE_INTERRUPT")


def test_a_read_rolled_back_under_it_is_abort_rollback(table):
    # Only when the rolled-back transaction changed the schema; otherwise it
    # reads on, as SQLite (M5-6).
    table.execute("INSERT INTO t VALUES (2, 'y')")  # opens the transaction
    table.execute("CREATE TABLE z(a)")
    cur = table.execute("SELECT v FROM t")
    cur.fetchone()
    table.rollback()
    raises(sqlio.OperationalError, 516, "SQLITE_ABORT_ROLLBACK", cur.fetchall)


@pytest.mark.parametrize(("code", "name"), [(10, "SQLITE_IOERR"), (1034, "SQLITE_IOERR_FSYNC")])
def test_io_errors_are_operational(code, name):
    # IO_ERROR and COMMIT_OUTCOME_UNKNOWN (an fsync that failed: the commit
    # may or may not be durable) need fault injection (C ABI tests).
    exc = mapped(code)
    assert type(exc) is sqlio.OperationalError
    assert exc.sqlite_errorname == name


def test_corrupt_is_a_database_error(path):
    con = sqlio.connect(path)
    con.execute("CREATE TABLE t(a)")
    con.executemany("INSERT INTO t VALUES (?)", [(i,) for i in range(500)])
    con.commit()
    con.close()
    con = sqlio.connect(path)
    root = con.execute("SELECT rootpage FROM sqlite_schema WHERE name = 't'").fetchone()[0]
    con.close()  # checkpoints: the table is in the file itself
    with open(path, "rb") as f:
        data = bytearray(f.read())
    page_size = int.from_bytes(data[16:18], "big")
    page_size = 65536 if page_size == 1 else page_size
    start = (root - 1) * page_size
    data[start:start + 16] = b"\xff" * 16  # the table's root page header
    with open(path, "wb") as f:
        f.write(data)
    con = sqlio.connect(path)
    raises(sqlio.DatabaseError, 11, "SQLITE_CORRUPT", lambda: con.execute("SELECT a FROM t").fetchall())
    con.close()


def test_not_a_database_is_a_database_error(path):
    with open(path, "w") as f:
        f.write("not a database file, only text" * 20)
    # As SQLite, which opens lazily (M5-6): connect() succeeds, every
    # statement fails.
    con = sqlio.connect(path)
    raises(sqlio.DatabaseError, 26, "SQLITE_NOTADB", con.execute, "SELECT 1 FROM sqlite_schema")
    raises(sqlio.DatabaseError, 26, "SQLITE_NOTADB", con.execute, "CREATE TABLE t(a)")
    con.close()


def test_a_file_read_only_for_sqlio_is_readonly(path):
    made = sqlite3.connect(path)  # auto-vacuum: readable by sqlio, not writable (ADR-0007)
    made.execute("PRAGMA auto_vacuum = FULL")
    made.execute("CREATE TABLE t(a)")
    made.commit()
    made.close()
    con = sqlio.connect(path)
    assert con.execute("SELECT a FROM t").fetchall() == []
    raises(sqlio.OperationalError, 8, "SQLITE_READONLY", con.execute, "INSERT INTO t VALUES (1)")
    con.close()


def test_a_read_only_connection_is_readonly(table, path):
    con = sqlio.connect(f"file:{path}?mode=ro", uri=True)
    raises(sqlio.OperationalError, 8, "SQLITE_READONLY", con.execute, "INSERT INTO t VALUES (3, 'z')")
    con.close()


def test_other_unsupported_statements_are_operational_errors(table):
    # SQLite reports what it cannot run as SQLITE_ERROR, which CPython raises
    # as OperationalError; NotSupportedError stays for what the layer itself
    # refuses (detect_types).
    raises(sqlio.OperationalError, 1, "SQLITE_ERROR", table.execute, "PRAGMA user_version")


def test_limits(table):
    # SQLITE_TOOBIG: a value longer than the length limit (setlimit comes
    # with M5-5; the engine connection's limit for now).
    table._native.limit(0, 100)  # SQLITE_LIMIT_LENGTH
    raises(sqlio.DataError, 18, "SQLITE_TOOBIG", table.execute, "SELECT ?", ("x" * 200,))
    # The limits SQLite reports as SQLITE_ERROR.
    raises(sqlio.OperationalError, 1, "SQLITE_ERROR", table.execute, "SELECT " + ", ".join(["1"] * 2001))
    # SQLITE_RANGE: a bind index out of range, which the DB-API layer never
    # makes (it counts the parameters first).
    exc = mapped(25)
    assert type(exc) is sqlio.InterfaceError and exc.sqlite_errorname == "SQLITE_RANGE"


def test_misuse():
    exc = mapped(21)
    assert type(exc) is sqlio.InterfaceError and exc.sqlite_errorname == "SQLITE_MISUSE"
    # Misuse the layer detects itself is a ProgrammingError, without a code.
    con = sqlio.connect(":memory:")
    cur = con.cursor()
    cur.close()
    with pytest.raises(sqlio.ProgrammingError) as info:
        cur.execute("SELECT 1")
    assert not hasattr(info.value, "sqlite_errorcode")
    assert not hasattr(info.value, "sqlite_errorname")
    con.close()


def test_no_memory_is_memory_error():
    assert type(mapped(7)) is MemoryError


def test_cannot_open(tmp_path):
    raises(sqlio.OperationalError, 14, "SQLITE_CANTOPEN",
           sqlio.connect, str(tmp_path / "no" / "such" / "dir" / "t.db"))


# --- Names and constants -------------------------------------------------------------

# CPython's other SQLITE_* constants (module.c, add_integer_constants): the
# authorizer's, the limits' (M5-5) and sqlite3_db_config's.
_AUTHORIZER = {
    "SQLITE_DENY", "SQLITE_IGNORE", "SQLITE_CREATE_INDEX", "SQLITE_CREATE_TABLE",
    "SQLITE_CREATE_TEMP_INDEX", "SQLITE_CREATE_TEMP_TABLE", "SQLITE_CREATE_TEMP_TRIGGER",
    "SQLITE_CREATE_TEMP_VIEW", "SQLITE_CREATE_TRIGGER", "SQLITE_CREATE_VIEW", "SQLITE_DELETE",
    "SQLITE_DROP_INDEX", "SQLITE_DROP_TABLE", "SQLITE_DROP_TEMP_INDEX", "SQLITE_DROP_TEMP_TABLE",
    "SQLITE_DROP_TEMP_TRIGGER", "SQLITE_DROP_TEMP_VIEW", "SQLITE_DROP_TRIGGER", "SQLITE_DROP_VIEW",
    "SQLITE_INSERT", "SQLITE_PRAGMA", "SQLITE_READ", "SQLITE_SELECT", "SQLITE_TRANSACTION",
    "SQLITE_UPDATE", "SQLITE_ATTACH", "SQLITE_DETACH", "SQLITE_ALTER_TABLE", "SQLITE_REINDEX",
    "SQLITE_ANALYZE", "SQLITE_CREATE_VTABLE", "SQLITE_DROP_VTABLE", "SQLITE_FUNCTION",
    "SQLITE_SAVEPOINT", "SQLITE_RECURSIVE",
}


def _is_result_code(name):
    return not (name in _AUTHORIZER or name.startswith(("SQLITE_LIMIT_", "SQLITE_DBCONFIG_")))


@pytest.mark.skipif(not hasattr(sqlite3, "SQLITE_IOERR_CORRUPTFS"),
                    reason="this sqlite3 was built against an SQLite older than 3.34")
def test_codes_are_cpythons():
    # Both ways against this Python's sqlite3, built against an SQLite (3.34+)
    # with every code module.c names: a misspelt or missing name fails.
    from sqlio._codes import _ERROR_CODES

    assert len(_ERROR_CODES) == 105
    for name, value in _ERROR_CODES.items():
        assert getattr(sqlio, name) == value
        assert getattr(sqlite3, name) == value, name
    theirs = {n for n in dir(sqlite3) if n.startswith("SQLITE_") and _is_result_code(n)}
    assert theirs == set(_ERROR_CODES)


def test_an_unknown_code_is_named_unknown():
    assert mapped(12345).sqlite_errorname == "unknown"
    assert mapped(1).sqlite_errorname == "SQLITE_ERROR"


@pytest.mark.parametrize(
    "case",
    ["syntax", "no table", "primary key", "rowid", "mismatch", "cannot open", "not a database", "too big",
     "full"],
)
def test_same_code_and_name_as_sqlite3(case, tmp_path):
    opened = []

    def connect(db, p):
        opened.append(db.connect(p))
        return opened[-1]

    def provoke(db, where):
        where.mkdir()
        p = str(where / "t.db")
        if case == "cannot open":
            return connect(db, str(where / "no" / "t.db"))
        if case == "not a database":
            with open(p, "w") as f:
                f.write("text " * 100)
            return connect(db, p).execute("SELECT 1 FROM sqlite_schema")
        con = connect(db, p)
        con.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, v)")
        con.execute("CREATE TABLE r(v)")
        con.execute("CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT, v)")
        con.execute("INSERT INTO a VALUES (9223372036854775807, 1)")
        con.execute("INSERT INTO t VALUES (1, 'x')")
        con.execute("INSERT INTO r(rowid, v) VALUES (9223372036854775807, 1)")
        sql = {
            "syntax": "SELEC 1",
            "no table": "SELECT * FROM missing",
            "primary key": "INSERT INTO t VALUES (1, 'y')",
            "rowid": "INSERT INTO r(rowid, v) VALUES (9223372036854775807, 2)",
            "mismatch": "INSERT INTO t(id) VALUES ('abc')",
            "full": "INSERT INTO a(v) VALUES (2)",
        }.get(case)
        if case == "too big":
            if hasattr(con, "setlimit"):
                con.setlimit(sqlite3.SQLITE_LIMIT_LENGTH, 100)
            else:
                con._native.limit(0, 100)
            return con.execute("SELECT ?", ("x" * 200,))
        return con.execute(sql)

    seen = {}
    for name, db in (("sqlite3", sqlite3), ("sqlio", sqlio)):
        with pytest.raises(db.Error) as info:
            provoke(db, tmp_path / name)
        seen[name] = (type(info.value).__name__, info.value.sqlite_errorcode, info.value.sqlite_errorname)
    for con in opened:
        con.close()
    assert seen["sqlio"] == seen["sqlite3"]
