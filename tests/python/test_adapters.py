"""Adapters, converters and detect_types (M6-2b), against CPython's sqlite3."""

import datetime
import decimal
import sqlite3
import subprocess
import sys
import threading
import warnings

import pytest

import sqlio
from sqlio import dbapi2

MODULES = [sqlite3, sqlio]


@pytest.fixture(autouse=True)
def registries():
    """Each test leaves both modules' adapters and converters as it found them."""
    saved = [(dict(m.adapters), dict(m.converters)) for m in MODULES]
    base = dbapi2._base_type_adapted
    try:
        yield
    finally:
        for m, (a, c) in zip(MODULES, saved):
            m.adapters.clear()
            m.adapters.update(a)
            m.converters.clear()
            m.converters.update(c)
        dbapi2._base_type_adapted = base


def outcome(fn):
    try:
        return ("value", fn())
    except Exception as e:  # noqa: BLE001 - compared below
        return (type(e).__name__, str(e))


def both(fn):
    """fn(module, connection) on each module; their outcomes."""
    results = []
    for mod in MODULES:
        con = mod.connect(":memory:", detect_types=mod.PARSE_DECLTYPES | mod.PARSE_COLNAMES)
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", DeprecationWarning)
                results.append(outcome(lambda: fn(mod, con)))
        finally:
            con.close()
    return results


def same(fn):
    theirs, ours = both(fn)
    assert ours == theirs


# --- Adapters ---------------------------------------------------------------------

class Point:
    def __init__(self, x, y):
        self.x, self.y = x, y


@pytest.mark.parametrize("named", [False, True])
@pytest.mark.parametrize("view", [False, True])
def test_adapter_can_reuse_a_buffer_between_bindings(named, view):
    # FR-PY-01. Each adapter may resize and refill the same buffer.
    def run(mod, con):
        buffer = bytearray()

        def adapt_point(point):
            buffer[:] = point.x
            return memoryview(buffer) if view else buffer

        mod.register_adapter(Point, adapt_point)
        a, b = Point(b"first", 0), Point(b"second", 0)
        con.execute("CREATE TABLE t(a BLOB, b BLOB)")
        if named:
            con.execute("INSERT INTO t VALUES (:a,:b)", {"a": a, "b": b})
        else:
            con.execute("INSERT INTO t VALUES (?,?)", (a, b))
        return con.execute("SELECT * FROM t").fetchone()

    assert both(run) == [("value", (b"first", b"second"))] * 2


def test_a_bound_bytearray_stays_free_to_resize():
    # FR-PY-01. A BLOB is copied when bound, as sqlite3 binds it
    # (SQLITE_TRANSIENT): the bytearray may grow after the execute, between
    # the rows of executemany, and in an adapter of a later parameter.
    def run(mod, con):
        con.execute("CREATE TABLE t(a BLOB, b)")
        scratch = bytearray(b"x")
        con.execute("INSERT INTO t VALUES (?, 0)", (scratch,))
        scratch.extend(b"y")

        def rows():
            for i in range(3):
                scratch[:] = b"r" * (i + 1)
                yield (scratch, i)
        con.executemany("INSERT INTO t VALUES (?, ?)", rows())

        def adapt_point(point):
            scratch[:] = b"resized by an adapter"
            return point.x
        mod.register_adapter(Point, adapt_point)
        before = bytearray(b"before")
        con.execute("INSERT INTO t VALUES (?, ?)", (before, Point(9, 0)))
        before.extend(b"!")
        return con.execute("SELECT a, b FROM t ORDER BY rowid").fetchall(), bytes(scratch)

    same(run)


def test_bind_failure_skips_later_adapters():
    def run(mod, con):
        calls = []
        mod.register_adapter(Point, lambda p: calls.append(p.x))
        with pytest.raises(OverflowError):
            con.execute("SELECT ?, ?", (2**80, Point(1, 2)))
        return calls

    assert both(run) == [("value", [])] * 2


def test_the_default_date_adapters():
    same(lambda m, c: c.execute("SELECT ?, ?, typeof(?)", (datetime.date(2024, 5, 6),
                                                         datetime.datetime(2024, 5, 6, 7, 8, 9, 123),
                                                         datetime.date(2001, 1, 1))).fetchone())


DEFAULTS_SCRIPT = """
import datetime, sqlite3, warnings
import sqlio
warnings.simplefilter("always")
for mod in (sqlite3, sqlio):
    con = mod.connect(":memory:", detect_types=mod.PARSE_DECLTYPES)
    with warnings.catch_warnings(record=True) as caught:
        warnings.simplefilter("always")
        con.execute("SELECT ?", (datetime.date(2024, 5, 6),))
    print(mod.__name__, "adapter", [(str(w.message), w.filename) for w in caught if w.category is DeprecationWarning])
    con.execute("CREATE TABLE t(d date)")
    with warnings.catch_warnings():
        warnings.simplefilter("ignore", DeprecationWarning)
        con.execute("INSERT INTO t VALUES ('2024-05-06')")
    with warnings.catch_warnings(record=True) as caught:
        warnings.simplefilter("always")
        row = con.execute("SELECT d FROM t").fetchone()
    print(mod.__name__, "converter", row, [(str(w.message), w.filename) for w in caught if w.category is DeprecationWarning])
    con.close()
"""


@pytest.mark.skipif(sys.version_info < (3, 12), reason="the defaults warn from 3.12")
def test_the_default_adapters_and_converters_are_deprecated():
    # In a fresh interpreter: a module that registers its own (Django's
    # backends do, on both modules) replaces the defaults for the process.
    out = subprocess.run([sys.executable, "-c", DEFAULTS_SCRIPT], capture_output=True,
                         text=True, check=True, timeout=60).stdout.splitlines()
    sqlite_lines = [line.split(" ", 1)[1] for line in out if line.startswith("sqlite3 ")]
    sqlio_lines = [line.split(" ", 1)[1] for line in out if line.startswith("sqlio ")]
    assert len(sqlio_lines) == 2
    assert sqlio_lines == sqlite_lines
    assert "default date adapter" in sqlio_lines[0]
    assert "default date converter" in sqlio_lines[1]
    assert "datetime.date(2024, 5, 6)" in sqlio_lines[1]
    assert "'<string>'" in sqlio_lines[0]  # the caller's, as CPython's: shown by the default filters in __main__


def test_a_registered_adapter():
    def run(m, c):
        m.register_adapter(Point, lambda p: f"{p.x};{p.y}")
        return c.execute("SELECT ?, typeof(?)", (Point(1, 2), Point(3, 4))).fetchone()
    same(run)


def test_an_adapter_for_its_exact_type_only():
    class Sub(Point):
        pass

    def run(m, c):
        m.register_adapter(Point, lambda p: "point")
        return c.execute("SELECT ?", (Sub(1, 2),)).fetchone()
    same(run)  # unsupported: no adapter for the subclass


def test_conform_and_adapt_and_alt():
    class Conforms:
        def __conform__(self, proto):
            return "conformed" if proto is sqlite3.PrepareProtocol or proto is sqlio.PrepareProtocol else None

    class Proto:
        @staticmethod
        def __adapt__(obj):
            return "adapted"

    class Declines:
        def __init__(self, error):
            self.error = error

        def __conform__(self, proto):
            if self.error is not None:
                raise self.error
            return None

    class ProtoDeclines:
        @staticmethod
        def __adapt__(obj):
            return None

    class ProtoRaisesTypeError:
        @staticmethod
        def __adapt__(obj):
            raise TypeError("no")

    class ConformingInt(int):
        def __conform__(self, proto):
            return "conformed int"

    for mod in MODULES:
        assert mod.adapt(Conforms()) == "conformed"
        assert mod.adapt(1, Proto) == "adapted"
        assert mod.adapt(object(), Proto, "alt") == "adapted"
        assert mod.adapt(object(), mod.PrepareProtocol, "alt") == "alt"
        with pytest.raises(mod.ProgrammingError, match="can't adapt"):
            mod.adapt(object())
        # None or TypeError means "not adapted": the next way, then alt.
        assert mod.adapt(Declines(None), mod.PrepareProtocol, "alt") == "alt"
        assert mod.adapt(Declines(TypeError("no")), mod.PrepareProtocol, "alt") == "alt"
        with pytest.raises(mod.ProgrammingError, match="can't adapt"):
            mod.adapt(Declines(TypeError("no")))
        with pytest.raises(ValueError):
            mod.adapt(Declines(ValueError("bad")))
        assert mod.adapt(Declines(None), ProtoDeclines, "alt") == "alt"
        assert mod.adapt(Declines(None), ProtoRaisesTypeError, "alt") == "alt"
    same(lambda m, c: c.execute("SELECT ?", (Conforms(),)).fetchone())
    # Only an exact int, float, str or bytearray skips adaptation (need_adapt).
    same(lambda m, c: c.execute("SELECT ?", (ConformingInt(5),)).fetchone())
    same(lambda m, c: c.execute("SELECT ?", (Declines(TypeError("no")),)).fetchone())


def test_an_adapter_for_a_base_type_adapts_every_value_of_it():
    def run(m, c):
        m.register_adapter(int, lambda i: i * 10)
        return c.execute("SELECT ?, ?, ?", (1, True, 2.5)).fetchone()
    same(run)


def test_an_adapter_that_raises_or_gives_an_unsupported_value():
    def raising(m, c):
        m.register_adapter(Point, lambda p: 1 / 0)
        return c.execute("SELECT ?, ?", (1, Point(1, 2))).fetchone()

    def unsupported(m, c):
        m.register_adapter(Point, lambda p: [p.x])
        return c.execute("SELECT ?", (Point(1, 2),)).fetchone()

    def none_adapter(m, c):
        m.register_adapter(Point, None)  # found, then called: TypeError
        return c.execute("SELECT ?", (Point(1, 2),)).fetchone()

    def decimal_value(m, c):
        m.register_adapter(decimal.Decimal, str)
        return c.execute("SELECT ?, typeof(?)", (decimal.Decimal("1.5"), decimal.Decimal("2"))).fetchone()
    same(raising)
    same(unsupported)
    same(none_adapter)
    same(decimal_value)


def test_named_parameters_are_adapted_too():
    def run(m, c):
        m.register_adapter(Point, lambda p: p.x + p.y)
        return c.execute("SELECT :p", {"p": Point(2, 3)}).fetchone()
    same(run)


def test_register_converter_takes_a_str():
    for mod in MODULES:
        with pytest.raises(TypeError):
            mod.register_converter(1, str)


def test_prepare_protocol():
    for mod in MODULES:
        assert isinstance(mod.PrepareProtocol(), mod.PrepareProtocol)
        assert isinstance(mod.PrepareProtocol(1, x=2), mod.PrepareProtocol)  # any arguments, ignored
        assert (datetime.date, mod.PrepareProtocol) in mod.adapters
        assert {"DATE", "TIMESTAMP"} <= set(mod.converters)


# --- Converters ---------------------------------------------------------------------

def setup_table(m, c):
    m.register_converter("number", lambda b: ("number", b))
    m.register_converter("Point", lambda b: ("point", b))
    # (NOT NULL after a type, also split off, comes with M6-4's constraints.)
    c.execute("CREATE TABLE t(a number(10), b NUMBER (5, 2), c point, d, e text, f blob)")
    c.execute("INSERT INTO t VALUES (42, 2.5, 'x;y', 'plain', 'text', x'00ff')")
    c.execute("INSERT INTO t VALUES (NULL, -1, NULL, NULL, NULL, NULL)")
    # Empty values: a converter is not called (a NULL sqlite3_column_blob).
    c.execute("INSERT INTO t VALUES ('', x'', '', x'', '', x'')")
    # Reals as the text a converter is given.
    c.execute("INSERT INTO t VALUES (0.1, 1e100, -2.5e-7, 1.0, 123456789012345678, 3.0)")


def test_converters_by_declared_type():
    def run(m, c):
        setup_table(m, c)
        return c.execute("SELECT a, b, c, d, e, f FROM t ORDER BY rowid").fetchall()
    same(run)


def test_converters_by_column_name():
    def run(m, c):
        setup_table(m, c)
        cur = c.execute('SELECT d AS "d [number]", e AS "e [nosuch]", a AS "a [point]", '
                        'f AS "f[number]", 1 AS "[point]", d AS "x [number] [point]" FROM t ORDER BY rowid')
        return cur.fetchall(), [col[0] for col in cur.description]
    same(run)


def test_column_names_without_parse_colnames_stay_whole():
    for mod in MODULES:
        con = mod.connect(":memory:", detect_types=mod.PARSE_DECLTYPES)
        cur = con.execute('SELECT 1 AS "a [number]"')
        assert [col[0] for col in cur.description] == ["a [number]"], mod.__name__
        con.close()


def test_a_converter_that_raises():
    def run(m, c):
        m.register_converter("boom", lambda b: 1 / 0)
        c.execute("CREATE TABLE t(a boom)")
        c.execute("INSERT INTO t VALUES (1)")
        return c.execute("SELECT a FROM t").fetchone()
    same(run)


def test_converters_and_text_factory():
    def run(m, c):
        setup_table(m, c)
        c.text_factory = bytes
        as_bytes = c.execute("SELECT a, d, e FROM t WHERE a IS NOT NULL").fetchone()
        c.text_factory = lambda b: b.decode().upper()
        return as_bytes, c.execute("SELECT a, d, e FROM t WHERE a IS NOT NULL").fetchone()
    same(run)


def test_converters_are_chosen_at_execute():
    def run(m, c):
        c.execute("CREATE TABLE t(a later)")
        c.execute("INSERT INTO t VALUES (1)")
        before = c.execute("SELECT a FROM t").fetchone()
        m.register_converter("later", lambda b: "converted")
        return before, c.execute("SELECT a FROM t").fetchone()
    same(run)


def test_detect_types_must_be_an_int():
    for mod in MODULES:
        with pytest.raises(TypeError):
            mod.connect(":memory:", detect_types="1")
        mod.connect(":memory:", detect_types=-1).close()  # any int
        with pytest.raises(OverflowError):
            mod.connect(":memory:", detect_types=2**31)

    class Flags:
        def __index__(self):
            return 1  # PARSE_DECLTYPES

    def run(m, c):
        c.close()
        c = m.connect(":memory:", detect_types=Flags())
        m.register_converter("flagged", lambda b: "converted")
        c.execute("CREATE TABLE t(a flagged)")
        c.execute("INSERT INTO t VALUES (1)")
        try:
            return c.execute("SELECT a FROM t").fetchone()
        finally:
            c.close()
    same(run)


def test_the_default_converters():
    def run(m, c):
        c.execute("CREATE TABLE t(d date, ts timestamp, ts2 TIMESTAMP)")
        c.execute("INSERT INTO t VALUES ('2024-05-06', '2024-05-06 07:08:09.5', '2024-05-06 07:08:09')")
        c.execute("INSERT INTO t VALUES ('', '', x'')")  # empty: None, the converter not called
        return c.execute("SELECT d, ts, ts2 FROM t ORDER BY rowid").fetchall()
    same(run)


# --- User code runs outside the connection's lock --------------------------------------

def _while_user_code_waits(register, run):
    """run(con) calls user code that register(con, wait) installed; while it
    waits, another thread uses the same connection, which must not block."""
    con = sqlio.connect(":memory:", detect_types=sqlio.PARSE_DECLTYPES, check_same_thread=False)
    other_done = threading.Event()
    other_result = []

    def other():
        other_result.append(con.execute("SELECT 2").fetchone())
        other_done.set()

    def wait(value):
        t = threading.Thread(target=other)
        t.start()
        finished = other_done.wait(10)
        t.join(10)
        assert finished, "the connection stayed locked while user code ran"
        return value

    try:
        register(con, wait)
        result = run(con)
    finally:
        con.close()
    assert other_result == [(2,)]
    return result


def test_an_adapter_runs_outside_the_lock():
    def register(con, wait):
        sqlio.register_adapter(Point, lambda p: wait(p.x))
    assert _while_user_code_waits(register, lambda con: con.execute("SELECT ?", (Point(7, 8),)).fetchone()) == (7,)


def test_a_converter_runs_outside_the_lock():
    def register(con, wait):
        sqlio.register_converter("slow", lambda b: wait(b.decode()))
        con.execute("CREATE TABLE t(a slow)")
        con.execute("INSERT INTO t VALUES ('x')")
    assert _while_user_code_waits(register, lambda con: con.execute("SELECT a FROM t").fetchone()) == ("x",)
