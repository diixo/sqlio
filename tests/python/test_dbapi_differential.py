"""The DB-API layer against CPython's sqlite3 (roadmap M5-3).

Each scenario runs the same calls through ``sqlite3`` and through ``sqlio``
and records a trace: values, rowcount, lastrowid, description, transaction
state, and errors. The traces must be equal. An error raised by the Python
layer is compared by class and message; an engine error by class and
sqlite_errorcode (the engines' messages differ, M5-6).
"""

import re
import sqlite3
import sys
import threading

import pytest

import sqlio


class Trace(list):
    def value(self, label, value):
        self.append((label, normalize(value)))

    def call(self, label, fn, *args, **kwargs):
        """Records what fn returns or raises; returns its result or None."""
        try:
            result = fn(*args, **kwargs)
        except Exception as e:  # noqa: BLE001 - the error is what is compared
            self.append((label, "raises", error_signature(e)))
            return None
        self.append((label, "returns", normalize(result)))
        return result

    def call_class(self, label, fn, *args):
        """As call, but an error by its class alone (for a message that
        changed between CPython versions)."""
        try:
            result = fn(*args)
        except Exception as e:  # noqa: BLE001
            self.append((label, "raises", type(e).__name__))
            return None
        self.append((label, "returns", normalize(result)))
        return result


def error_signature(e):
    name = type(e).__name__
    code = getattr(e, "sqlite_errorcode", None)
    if code is not None:
        return (name, code, getattr(e, "sqlite_errorname", None))
    # Thread ids differ between runs and can be short (Windows: two digits).
    text = re.sub(r"thread id \d+", "thread id N", str(e))
    return (name, re.sub(r"\d{3,}", "N", text).replace("sqlio.", "sqlite3."))


def normalize(value):
    if isinstance(value, (sqlite3.Row, sqlio.Row)):
        return ("Row", tuple(normalize(v) for v in value), tuple(value.keys()))
    if isinstance(value, (sqlite3.Cursor, sqlio.Cursor)):
        return "cursor"
    if isinstance(value, (list, tuple)):
        return type(value)(normalize(v) for v in value)
    if isinstance(value, float) and value != value:
        return "nan"
    return value


SCENARIOS = []


def scenario(fn=None, *, since=None):
    """A scenario; `since`: the first CPython whose sqlite3 has what it uses
    (``autocommit`` and LEGACY_TRANSACTION_CONTROL came with 3.12)."""
    def add(fn):
        marks = []
        if since is not None:
            marks.append(pytest.mark.skipif(
                sys.version_info < since,
                reason=f"sqlite3 of Python {sys.version_info[0]}.{sys.version_info[1]} lacks it"))
        SCENARIOS.append(pytest.param(fn, id=fn.__name__, marks=marks))
        return fn
    return add(fn) if fn is not None else add


def state(t, label, con, cur=None):
    t.value(label + ".in_transaction", con.in_transaction)
    if cur is not None:
        t.value(label + ".rowcount", cur.rowcount)
        t.value(label + ".lastrowid", cur.lastrowid)
        t.value(label + ".description", cur.description)


@scenario
def values_round_trip(db, t, path):
    con = db.connect(":memory:")
    con.execute("CREATE TABLE t(a)")
    values = [0, 1, -1, 2**63 - 1, -(2**63), 1.5, -0.0, 1e300, "", "text", "юникод 😀",
              b"", b"\x00\x01\xff", None, True, False, bytearray(b"ba"), memoryview(b"mv")]
    for i, v in enumerate(values):
        t.call(f"select {i} {type(v).__name__}", lambda v=v: con.execute("SELECT ?", (v,)).fetchall())
        con.execute("INSERT INTO t VALUES (?)", (v,))
    t.call("stored", lambda: con.execute("SELECT a FROM t").fetchall())
    t.call("overflow", con.execute, "SELECT ?", (2**63,))
    t.call("unsupported", con.execute, "SELECT ?", ([1],))
    t.call("unsupported object", con.execute, "SELECT ?", (object(),))
    con.close()


@scenario
def counts_and_description(db, t, path):
    con = db.connect(":memory:")
    cur = con.cursor()
    state(t, "new", con, cur)
    cur.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, v)")
    state(t, "create", con, cur)
    cur.execute("INSERT INTO t(v) VALUES (?)", ("a",))
    state(t, "insert", con, cur)
    cur.executemany("INSERT INTO t(v) VALUES (?)", [("b",), ("c",), ("d",)])
    state(t, "executemany", con, cur)
    cur.execute("UPDATE t SET v = v || '!' WHERE id > ?", (1,))
    state(t, "update", con, cur)
    cur.execute("DELETE FROM t WHERE id = 4")
    state(t, "delete", con, cur)
    cur.execute("SELECT id, v AS value FROM t ORDER BY id")
    state(t, "select", con, cur)
    t.call("rows", cur.fetchall)
    state(t, "fetched", con, cur)
    cur.execute("SELECT id FROM t WHERE id < 0")
    state(t, "empty select", con, cur)
    t.call("bad", cur.execute, "SELECT nope FROM t")
    state(t, "after error", con, cur)
    t.value("total_changes", con.total_changes)
    con.close()


@scenario
def legacy_transactions(db, t, path):
    con = db.connect(path)
    con.execute("CREATE TABLE t(a)")
    state(t, "after create", con)
    con.execute("INSERT INTO t VALUES (1)")
    state(t, "after insert", con)
    con.commit()
    state(t, "after commit", con)
    con.execute("SELECT a FROM t").fetchall()
    state(t, "after select", con)
    con.execute("UPDATE t SET a = 2")
    con.rollback()
    t.call("rolled back", lambda: con.execute("SELECT a FROM t").fetchall())
    con.commit()  # nothing open: a no-op
    con.rollback()
    t.value("isolation_level", con.isolation_level)
    con.isolation_level = "immediate"
    t.value("isolation_level set", con.isolation_level)
    con.execute("INSERT INTO t VALUES (3)")
    state(t, "immediate insert", con)
    con.isolation_level = None  # commits what is open
    state(t, "isolation None", con)
    con.execute("INSERT INTO t VALUES (4)")
    state(t, "autocommit insert", con)
    con.execute("BEGIN")
    con.execute("INSERT INTO t VALUES (5)")
    state(t, "explicit begin", con)
    con.rollback()
    t.call("isolation bad", setattr, con, "isolation_level", "SERIALIZABLE")
    t.call("isolation type", setattr, con, "isolation_level", 1)
    t.value("isolation after bad", con.isolation_level)
    t.call("rows", lambda: con.execute("SELECT a FROM t ORDER BY a").fetchall())
    con.close()
    other = db.connect(path)
    t.call("persisted", lambda: other.execute("SELECT a FROM t ORDER BY a").fetchall())
    other.close()


@scenario(since=(3, 12))
def autocommit_false(db, t, path):
    con = db.connect(path, autocommit=False)
    state(t, "opened", con)
    t.value("autocommit", con.autocommit)
    con.execute("CREATE TABLE t(a)")
    con.execute("INSERT INTO t VALUES (1)")
    con.commit()
    state(t, "after commit", con)
    con.execute("INSERT INTO t VALUES (2)")
    con.rollback()
    state(t, "after rollback", con)
    con.execute("INSERT INTO t VALUES (3)")
    con.close()  # rolls back
    con = db.connect(path)
    t.call("rows", lambda: con.execute("SELECT a FROM t ORDER BY a").fetchall())
    con.autocommit = False
    state(t, "set False", con)
    con.execute("INSERT INTO t VALUES (4)")
    con.autocommit = True  # commits
    state(t, "set True", con)
    con.execute("BEGIN")
    con.commit()  # a no-op with autocommit=True
    state(t, "commit under True", con)
    con.rollback()
    state(t, "rollback under True", con)
    t.call("bad autocommit", setattr, con, "autocommit", 2)
    t.call("bad autocommit str", setattr, con, "autocommit", "yes")
    t.value("autocommit kept", con.autocommit)
    con.autocommit = db.LEGACY_TRANSACTION_CONTROL
    t.value("legacy", con.autocommit)
    t.call("rows", lambda: con.execute("SELECT a FROM t ORDER BY a").fetchall())
    con.close()


@scenario
def executescript(db, t, path):
    con = db.connect(path)
    con.execute("CREATE TABLE t(a)")
    con.execute("INSERT INTO t VALUES (1)")
    state(t, "pending", con)
    cur = con.executescript(
        "INSERT INTO t VALUES (2); -- a comment\n INSERT INTO t VALUES (3); /* c */ ")
    state(t, "script", con, cur)
    t.call("script error", con.executescript,
           "INSERT INTO t VALUES (4); SELECT nope; INSERT INTO t VALUES (5);")
    con.execute("CREATE TABLE k(id INTEGER PRIMARY KEY)")
    t.call("script step error", con.executescript,
           "INSERT INTO k VALUES (1); INSERT INTO k VALUES (1); INSERT INTO k VALUES (2);")
    t.call("after step error", lambda: con.execute("SELECT id FROM k").fetchall())
    t.call("script type", con.executescript, b"SELECT 1")
    t.call("script nul", con.executescript, "SELECT 1;\0")
    con.executescript("BEGIN; INSERT INTO t VALUES (6);")
    state(t, "script begin", con)
    con.rollback()
    t.call("rows", lambda: con.execute("SELECT a FROM t ORDER BY a").fetchall())
    con.close()


@scenario
def fetching(db, t, path):
    con = db.connect(":memory:")
    con.execute("CREATE TABLE t(a)")
    con.executemany("INSERT INTO t VALUES (?)", [(i,) for i in range(10)])
    cur = con.execute("SELECT a FROM t ORDER BY a")
    t.call("fetchone", cur.fetchone)
    t.call("fetchmany default", cur.fetchmany)
    cur.arraysize = 3
    t.call("fetchmany arraysize", cur.fetchmany)
    t.call("fetchmany 2", cur.fetchmany, 2)
    t.call("iterate", lambda: [r for r in cur])
    t.call("fetchone done", cur.fetchone)
    t.call("fetchmany done", cur.fetchmany, 5)
    t.call("fetchall done", cur.fetchall)
    # Two cursors reading the same SQL at once.
    a = con.execute("SELECT a FROM t WHERE a < ?", (3,))
    b = con.execute("SELECT a FROM t WHERE a < ?", (3,))
    t.call("interleaved", lambda: [a.fetchone(), b.fetchone(), a.fetchall(), b.fetchall()])
    c = con.execute("SELECT a FROM t ORDER BY a")
    c.fetchone()
    c.execute("SELECT a FROM t WHERE a = 9")  # drops the pending rows
    t.call("re-executed", c.fetchall)
    d = con.execute("SELECT a FROM t ORDER BY a")
    d.fetchone()
    d.execute("SELECT 1")  # resets the pending read, so the table can go
    t.call("drop after re-execute", lambda: con.execute("DROP TABLE t").rowcount)
    con.close()


@scenario(since=(3, 12))
def programming_errors(db, t, path):
    con = db.connect(":memory:")
    con.execute("CREATE TABLE t(a, b)")
    t.call("two statements", con.execute, "SELECT 1; SELECT 2")
    t.call("trailing comment", lambda: con.execute("SELECT 1; -- c").fetchall())
    t.call("trailing open comment", lambda: con.execute("SELECT 1; /* c").fetchall())
    t.call("too few", con.execute, "INSERT INTO t VALUES (?, ?)", (1,))
    t.call("too many", con.execute, "SELECT ?", (1, 2))
    t.call("dict", con.execute, "SELECT ?", {"a": 1})
    t.call("dict no params", lambda: con.execute("SELECT 1", {"a": 1}).fetchall())
    t.call("int params", con.execute, "SELECT ?", 5)
    t.call("None params", con.execute, "SELECT 1", None)
    t.call("str params", lambda: con.execute("SELECT ?", "x").fetchall())
    t.call("generator many", lambda: con.executemany(
        "INSERT INTO t VALUES (?, ?)", ((i, i) for i in range(3))).rowcount)
    t.call("many select", con.executemany, "SELECT ?", [(1,)])
    t.call("nul", con.execute, "SELECT 1\0")
    t.call("sql type", con.execute, 1)
    t.call("many sql type", con.executemany, 1, [])
    t.call("empty", lambda: (lambda c: (c.fetchall(), c.description, c.rowcount, c.lastrowid))(
        con.execute("")))
    t.call("comment only", lambda: con.execute("-- nothing").fetchall())
    t.call("empty with params", con.execute, "", (1,))
    t.call("empty many", con.executemany, "", [()])
    cur = con.cursor()
    cur.close()
    t.call("closed cursor", cur.execute, "SELECT 1")
    t.call("closed cursor fetch", cur.fetchone)
    t.call("closed cursor close", cur.close)
    t.call("cursor of other", lambda: db.Cursor(1))
    open_cur = con.execute("SELECT 1")
    con.close()
    t.call("closed db execute", con.execute, "SELECT 1")
    t.call("closed db cursor", con.cursor)
    t.call("closed db commit", con.commit)
    t.call("closed db fetch", open_cur.fetchall)
    t.call("closed db in_transaction", lambda: con.in_transaction)
    t.call("closed db total_changes", lambda: con.total_changes)
    t.call("closed db isolation", lambda: con.isolation_level)
    t.call("close twice", con.close)
    t.call("connect bad isolation", db.connect, ":memory:", isolation_level="READ")
    t.call("connect bad autocommit", db.connect, ":memory:", autocommit="no")


@scenario
def engine_errors(db, t, path):
    con = db.connect(":memory:")
    t.call("syntax", con.execute, "SELEC 1")
    t.call("no table", con.execute, "SELECT a FROM missing")
    con.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, v)")
    con.execute("INSERT INTO t VALUES (1, 'a')")
    t.call("primary key", con.execute, "INSERT INTO t VALUES (1, 'b')")
    state(t, "after constraint", con)
    t.call("many with failure", con.executemany, "INSERT INTO t VALUES (?, 'x')",
           [(3,), (1,), (4,)])
    t.call("rows", lambda: con.execute("SELECT id FROM t ORDER BY id").fetchall())
    cur = con.execute("INSERT INTO t VALUES (10, 'x')")
    t.value("rowcount before", cur.rowcount)
    t.call("failing insert", cur.execute, "INSERT INTO t VALUES (10, 'y')")
    t.value("rowcount after error", cur.rowcount)
    t.call("commit outside", con.execute, "COMMIT")
    con.close()


@scenario
def rows(db, t, path):
    con = db.connect(":memory:")
    con.row_factory = db.Row
    cur = con.execute("SELECT 1 AS One, 'x' AS two, NULL AS ÄÖ")
    r = cur.fetchone()
    t.value("row", r)
    for key in (0, -1, 2, "one", "ONE", "Two", "äö", "ÄÖ", slice(0, 2), 3, "nope", 1.5, None):
        t.call(f"row[{key!r}]", lambda key=key: r[key])
    t.value("len", len(r))
    t.value("list", list(r))
    t.value("in", "x" in r)
    again = con.execute("SELECT 1 AS One, 'x' AS two, NULL AS ÄÖ").fetchone()
    t.value("equal", r == again)
    t.value("hash equal", hash(r) == hash(again))
    t.value("not equal tuple", r == (1, "x", None))
    t.value("ne", r != again)
    other = con.execute("SELECT 1 AS one, 'x' AS two, NULL AS ÄÖ").fetchone()
    t.value("other names", r == other)
    t.call("row from tuple", lambda: tuple(db.Row(cur, (5, 6))))
    t.call("row bad data", db.Row, cur, [1])
    con.row_factory = lambda c, row: {d[0]: v for d, v in zip(c.description, row)}
    t.call("dict factory", lambda: con.execute("SELECT 1 AS a, 2 AS b").fetchall())
    cur = con.cursor()
    cur.row_factory = None
    t.call("cursor own factory", lambda: cur.execute("SELECT 1 AS a").fetchall())
    con.close()


@scenario
def text_factories(db, t, path):
    con = db.connect(":memory:")
    con.execute("CREATE TABLE t(a)")
    con.execute("INSERT INTO t VALUES ('héllo'), (x'00ff'), (1)")
    for factory in (bytes, bytearray, str, lambda b: b.decode("utf-8").upper(), len):
        con.text_factory = factory
        t.call(f"factory {getattr(factory, '__name__', 'lambda')}",
               lambda: con.execute("SELECT a FROM t").fetchall())
    con.text_factory = str
    con.execute("INSERT INTO t VALUES (CAST(x'61ff62' AS TEXT))")
    t.call("invalid utf-8", lambda: con.execute("SELECT a AS col FROM t").fetchall())
    con.execute("INSERT INTO t VALUES (CAST(? AS TEXT))", (b"x" * 300 + b"\xff",))
    t.call("long invalid utf-8", lambda: con.execute("SELECT a AS col FROM t WHERE rowid = 5").fetchall())
    con.text_factory = bytes
    t.call("invalid utf-8 bytes", lambda: con.execute("SELECT a FROM t WHERE rowid = 4").fetchall())
    con.close()


@scenario
def recursive_use(db, t, path):
    con = db.connect(":memory:")
    con.execute("CREATE TABLE t(a)")
    con.execute("INSERT INTO t VALUES ('a'), ('b')")
    cur = con.cursor()
    con.text_factory = lambda b: cur.fetchone()
    cur.execute("SELECT a FROM t")
    t.call("fetch inside fetch", cur.fetchall)
    con.text_factory = lambda b: cur.execute("SELECT 1")
    cur.execute("SELECT 'a'")
    t.call("execute inside fetch", cur.fetchall)
    con.text_factory = lambda b: cur.close()
    cur.execute("SELECT 'a'")
    t.call("close inside fetch", cur.fetchall)
    con.text_factory = str
    t.call("usable after", lambda: cur.execute("SELECT 'c'").fetchall())
    con.close()


@scenario
def dropped_cursors(db, t, path):
    con = db.connect(":memory:")
    con.execute("CREATE TABLE t(a)")
    con.executemany("INSERT INTO t VALUES (?)", [(1,), (2,), (3,)])
    t.value("one-shot", con.execute("SELECT a FROM t").fetchone())  # its cursor goes at once
    cur = con.execute("SELECT a FROM t")
    for row in cur:
        break
    del cur
    t.call("same SQL again", lambda: con.execute("SELECT a FROM t").fetchall())
    t.call("drop table", lambda: con.execute("DROP TABLE t").rowcount)
    con.close()


@scenario
def reinitialized(db, t, path):
    con = db.connect(":memory:")
    con.execute("CREATE TABLE t(a)")
    con.executemany("INSERT INTO t VALUES (?)", [(1,), (2,)])
    cur = con.execute("SELECT a FROM t")
    con.__init__(path)
    t.call("cursor on the new database", lambda: cur.execute("SELECT 1").fetchall())
    t.call("old table gone", con.execute, "SELECT a FROM t")
    t.call("closed cursor of old", lambda: (cur.close(), cur.fetchall()))
    con.close()


@scenario
def subclasses_and_arguments(db, t, path):
    class OwnCursor(db.Cursor):
        pass

    class OverridesCursor(db.Connection):
        def cursor(self, factory=OwnCursor):
            return super().cursor(factory)

    con = db.connect(":memory:", factory=OverridesCursor)
    t.value("execute's cursor", type(con.execute("SELECT 1")).__name__)
    t.value("cursor()", type(con.cursor()).__name__)
    con.close()

    class NoInitCursor(db.Cursor):
        def __init__(self, connection):
            pass

    con = db.connect(":memory:")
    c = NoInitCursor(con)
    for name in ("fetchone", "fetchall", "close"):
        t.call("no init " + name, getattr(c, name))
    t.call("no init execute", c.execute, "SELECT 1")
    con.close()

    class NoInitConnection(db.Connection):
        def __init__(self):
            pass

    n = NoInitConnection()
    t.call("no init connection execute", n.execute, "SELECT 1")
    t.call("no init connection close", n.close)
    t.call("no init connection commit", n.commit)
    t.call("no init connection total_changes", lambda: n.total_changes)

    con = db.connect(":memory:")
    cur = con.execute("SELECT 1")
    for name in ("rowcount", "lastrowid", "description"):
        def set_it(name=name):
            try:
                setattr(cur, name, 5)
            except AttributeError:
                return "AttributeError"
            return "set"
        t.call("set " + name, set_it)
    t.call_class("fetchmany None", cur.fetchmany, None)  # 3.13 words it otherwise
    t.call_class("fetchmany str", cur.fetchmany, "2")
    t.call("fetchmany bool", lambda: cur.fetchmany(True))
    t.call("arraysize index", lambda: (setattr(cur, "arraysize", True), cur.arraysize))
    t.call("timeout str", db.connect, ":memory:", timeout="5")
    t.call("execute type on closed", lambda: (con.close(), con.execute(1)))


@scenario(since=(3, 12))
def threads_autocommit(db, t, path):
    con = db.connect(":memory:")
    seen = []

    def other():
        try:
            seen.append(con.autocommit)
        except Exception as e:  # noqa: BLE001
            seen.append(error_signature(e))

    thread = threading.Thread(target=other)
    thread.start()
    thread.join()
    t.value("autocommit from another thread", seen)
    con.close()


@scenario
def named_parameters(db, t, path):
    con = db.connect(":memory:")
    con.execute("CREATE TABLE t(a, b)")
    t.call("dict", lambda: con.execute("SELECT :a, @b, $c, :a", {"a": 1, "b": "x", "c": None}).fetchall())
    t.call("numbered names", lambda: con.execute("SELECT ?2, ?1, :x", {"1": "one", "2": "two", "x": 3}).fetchall())
    t.call("extra keys", lambda: con.execute("SELECT :a", {"a": 1, "unused": 2}).fetchall())
    t.call("missing", con.execute, "SELECT :a, :b", {"a": 1})
    t.call("nameless", con.execute, "SELECT :a, ?", {"a": 1})
    t.call("qmark with dict", con.execute, "SELECT ?", {"a": 1})

    class Defaulting(dict):
        def __missing__(self, key):
            return key.upper()

    t.call("dict subclass", lambda: con.execute("SELECT :a, :zz", Defaulting(a=1)).fetchall())

    class Raising(dict):
        def __missing__(self, key):
            raise LookupError("no " + key)

    if sys.version_info >= (3, 13):  # before, any LookupError became "did not supply"
        t.call("raising subclass", con.execute, "SELECT :a", Raising())
    t.call("unsupported value", con.execute, "SELECT :a", {"a": [1]})
    t.call("unsupported before missing", con.execute, "SELECT :a, :b", {"a": [1]})
    t.call("unsupported before short", con.execute, "SELECT ?, ?", ([1], 2))
    import types

    t.call("mappingproxy", con.execute, "SELECT :a", types.MappingProxyType({"a": 1}))
    t.call("mappingproxy qmark", con.execute, "SELECT ?", types.MappingProxyType({"a": 1}))
    t.call("range as sequence", lambda: con.execute("SELECT ?, ?", range(2)).fetchall())
    cur = con.executemany("INSERT INTO t VALUES (:x, :y)", [{"x": 1, "y": 2}, {"x": 3, "y": 4}])
    t.value("executemany rowcount", cur.rowcount)
    t.call("rows", lambda: con.execute("SELECT a, b FROM t ORDER BY a").fetchall())
    t.call("positional numbered", lambda: con.execute("SELECT ?2, ?1", (1, 2)).fetchall())
    con.close()


@scenario(since=(3, 14))
def named_parameters_with_a_sequence(db, t, path):
    # 3.12 and 3.13 warned and bound by position; 3.14 refuses.
    con = db.connect(":memory:")
    t.call("sequence for names", con.execute, "SELECT :a, :b", (1, 2))
    t.call("sequence for mixed", con.execute, "SELECT ?, :b", (1, 2))
    con.close()


@scenario
def limits(db, t, path):
    con = db.connect(":memory:")
    for category in (db.SQLITE_LIMIT_LENGTH, db.SQLITE_LIMIT_VARIABLE_NUMBER, db.SQLITE_LIMIT_COLUMN):
        con.setlimit(category, 500)
        t.value(f"set {category}", (con.getlimit(category), con.setlimit(category, 600), con.getlimit(category)))
        t.value(f"negative {category}", (con.setlimit(category, -1), con.getlimit(category)))
    con.setlimit(db.SQLITE_LIMIT_LENGTH, 100)
    t.call("over the length limit", con.execute, "SELECT ?", ("x" * 200,))
    con.setlimit(db.SQLITE_LIMIT_VARIABLE_NUMBER, 2)
    t.call("over the variable limit", con.execute, "SELECT ?, ?, ?", (1, 2, 3))
    t.call("names over the variable limit", con.execute, "SELECT :a, :b, :c", {"a": 1, "b": 2, "c": 3})
    for bad in (-1, 99, "x", 1.5, 2**40, None):
        t.call(f"getlimit {bad!r}", con.getlimit, bad)
    t.call("setlimit bad", con.setlimit, db.SQLITE_LIMIT_LENGTH, "x")
    t.value("constants", [getattr(db, name) for name in sorted(n for n in dir(db) if n.startswith("SQLITE_LIMIT_"))])
    con.close()
    t.call("closed", con.getlimit, db.SQLITE_LIMIT_LENGTH)


@scenario
def complete_statements(db, t, path):
    for sql in ("", ";", "SELECT 1", "SELECT 1;", "SELECT 1; SELECT", "SELECT ';'", "SELECT ';';",
                "SELECT 1 -- c;", "SELECT 1; /* c */", "SELECT 1 /* ; */", "SELECT [a;];",
                "CREATE TRIGGER x AFTER INSERT ON t BEGIN SELECT 1; END;",
                "CREATE TRIGGER x AFTER INSERT ON t BEGIN SELECT 1;", "EXPLAIN SELECT 1;", "-- c\n;"):
        t.call(repr(sql), db.complete_statement, sql)
    t.call("not str", db.complete_statement, b"SELECT 1;")
    t.call("unencodable before nul", db.complete_statement, "\ud800\0")
    con = db.connect(":memory:")
    t.call("script unencodable before nul", con.executescript, "\ud800\0")
    t.call("query unencodable before nul", con.execute, "SELECT '\ud800'\0")
    con.close()
    t.call("nul", db.complete_statement, "SELECT 1;\0")
    t.call("keyword", lambda: db.complete_statement(statement="SELECT 1;"))


@scenario
def rollback_with_a_pending_read(db, t, path):
    con = db.connect(":memory:", isolation_level=None)
    con.execute("CREATE TABLE t(a)")
    con.executemany("INSERT INTO t VALUES (?)", [(1,), (2,), (3,)])
    con.execute("BEGIN")
    cur = con.execute("SELECT a FROM t ORDER BY a")
    t.call("first", cur.fetchone)
    con.execute("INSERT INTO t VALUES (4)")
    con.execute("ROLLBACK")
    t.call("reads on", cur.fetchall)
    con.execute("BEGIN")
    # No ORDER BY: SQLite's rows of a sort are already in its sorter, which a
    # schema change does not trip (SQL spec §9).
    cur = con.execute("SELECT a FROM t")
    t.call("first again", cur.fetchone)
    con.execute("CREATE TABLE z(b)")
    con.execute("ROLLBACK")
    t.call("schema changed", cur.fetchall)
    # The writes came before the SELECT: none of them shows after ROLLBACK.
    con.executemany("INSERT INTO t VALUES (?)", [(i,) for i in range(10, 210)])
    con.execute("BEGIN")
    con.execute("INSERT INTO t VALUES (999)")
    con.execute("UPDATE t SET a = -a WHERE a IN (3, 150)")
    con.execute("DELETE FROM t WHERE a IN (2, 120)")
    cur = con.execute("SELECT a FROM t")  # automatic rowids differ by design (SQL spec §9)
    t.call("first of many", cur.fetchone)
    con.execute("ROLLBACK")
    t.call("rest without the writes", cur.fetchall)
    # Own inserts no committed row bounds (an empty table).
    con.execute("CREATE TABLE e(a)")
    con.execute("BEGIN")
    con.executemany("INSERT INTO e VALUES (?)", [(1,), (2,), (3,), (4,)])
    cur = con.execute("SELECT a FROM e")
    t.call("first insert", cur.fetchone)
    con.execute("ROLLBACK")
    t.call("none of the inserts", cur.fetchall)
    con.close()


@scenario
def not_a_database(db, t, path):
    with open(path, "w") as f:
        f.write("not a database " * 50)
    con = db.connect(path)
    t.value("connected", True)
    t.call("first statement", con.execute, "SELECT 1 FROM sqlite_schema")
    t.call("again", con.execute, "CREATE TABLE t(a)")
    con.close()


@scenario
def largest_rowid_taken(db, t, path):
    con = db.connect(":memory:")
    con.execute("CREATE TABLE r(v)")
    con.execute("INSERT INTO r(rowid, v) VALUES (9223372036854775807, 1)")
    t.call("random rowid", lambda: con.execute("INSERT INTO r(v) VALUES (2)").rowcount)
    t.call("in range", lambda: 1 <= con.execute("SELECT rowid FROM r WHERE v = 2").fetchone()[0] <= 2**62)
    con.execute("CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT, v)")
    con.execute("INSERT INTO a VALUES (9223372036854775807, 1)")
    t.call("autoincrement", con.execute, "INSERT INTO a(v) VALUES (2)")
    con.close()


@scenario
def context_manager(db, t, path):
    con = db.connect(path)
    con.execute("CREATE TABLE t(a)")
    with con:
        con.execute("INSERT INTO t VALUES (1)")
    state(t, "committed", con)
    try:
        with con:
            con.execute("INSERT INTO t VALUES (2)")
            raise KeyError("boom")
    except KeyError:
        pass
    state(t, "rolled back", con)
    t.call("rows", lambda: con.execute("SELECT a FROM t").fetchall())
    t.value("enter returns", con.__enter__() is con)
    t.value("exit returns", con.__exit__(None, None, None))
    con.close()
    t.call("closed enter", con.__enter__)


@scenario
def threads(db, t, path):
    con = db.connect(":memory:")
    errors = []

    def other():
        for fn in (lambda: con.execute("SELECT 1"), con.cursor, con.commit, con.close,
                   lambda: con.total_changes, lambda: con.getlimit(0), lambda: con.setlimit(0, 5)):
            try:
                fn()
                errors.append("ok")
            except Exception as e:  # noqa: BLE001
                errors.append(error_signature(e))

    thread = threading.Thread(target=other)
    thread.start()
    thread.join()
    t.value("other thread", errors)
    shared = db.connect(":memory:", check_same_thread=False)
    result = []
    thread = threading.Thread(target=lambda: result.append(shared.execute("SELECT 7").fetchone()))
    thread.start()
    thread.join()
    t.value("shared", result)
    con.close()
    shared.close()


@scenario
def two_connections(db, t, path):
    a = db.connect(path)
    b = db.connect(path)
    a.execute("CREATE TABLE t(a)")
    a.commit()
    a.execute("INSERT INTO t VALUES (1)")
    a.commit()
    t.call("b sees commit", lambda: b.execute("SELECT a FROM t").fetchall())
    b.execute("INSERT INTO t VALUES (2)")
    b.commit()
    t.call("a sees b", lambda: a.execute("SELECT a FROM t ORDER BY a").fetchall())
    a.close()
    b.close()


@scenario
def statement_cache(db, t, path):
    con = db.connect(":memory:", cached_statements=2)
    con.execute("CREATE TABLE t(a)")
    for i in range(5):
        con.execute(f"INSERT INTO t VALUES ({i % 3})")
    for sql in ("SELECT a FROM t WHERE a = 0", "SELECT a FROM t WHERE a = 1",
                "SELECT a FROM t WHERE a = 2", "SELECT a FROM t WHERE a = 0"):
        t.call(sql, lambda sql=sql: con.execute(sql).fetchall())
    con.close()
    con = db.connect(":memory:", cached_statements=0)
    t.call("no cache", lambda: [con.execute("SELECT 1").fetchall() for _ in range(3)])
    con.close()


@scenario(since=(3, 12))
def connect_forms(db, t, path):
    import pathlib

    con = db.connect(pathlib.Path(path))
    con.execute("CREATE TABLE t(a)")
    con.commit()
    con.close()
    con = db.connect(database=path, timeout=1.0, isolation_level=None)
    t.value("isolation", con.isolation_level)
    t.call("tables", lambda: con.execute("SELECT name FROM sqlite_schema").fetchall())
    con.close()

    class Custom(db.Connection):
        pass

    con = db.connect(":memory:", factory=Custom)
    t.value("factory", type(con).__name__)
    con.close()

    class MyCursor(db.Cursor):
        pass

    con = db.connect(":memory:")
    t.value("cursor factory", type(con.cursor(MyCursor)).__name__)
    t.call("bad cursor factory", con.cursor, lambda c: 1)
    t.value("module", (db.apilevel, db.paramstyle, db.LEGACY_TRANSACTION_CONTROL))
    t.value("exceptions on connection", con.ProgrammingError is db.ProgrammingError)
    t.value("hierarchy", [c.__mro__[1].__name__ for c in (
        db.Warning, db.Error, db.InterfaceError, db.DatabaseError, db.DataError,
        db.OperationalError, db.IntegrityError, db.InternalError, db.ProgrammingError,
        db.NotSupportedError)])
    con.close()


@pytest.mark.parametrize("scenario_fn", SCENARIOS)
def test_same_as_sqlite3(scenario_fn, tmp_path):
    traces = {}
    for name, db in (("sqlite3", sqlite3), ("sqlio", sqlio)):
        t = Trace()
        (tmp_path / name).mkdir()
        scenario_fn(db, t, str(tmp_path / name / "test.db"))
        traces[name] = t
    expected, actual = traces["sqlite3"], traces["sqlio"]
    for want, got in zip(expected, actual):
        assert got == want
    assert len(actual) == len(expected)
