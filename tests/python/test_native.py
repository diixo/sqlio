"""The native core (_sqlio): connections and statements over the C ABI."""

import gc
import sys
import threading
import time

import pytest

from sqlio import _sqlio

RW_CREATE = _sqlio.OPEN_READWRITE | _sqlio.OPEN_CREATE


def connect(path=":memory:", timeout_ms=0):
    return _sqlio.connect(path, RW_CREATE, timeout_ms)


def run(conn, sql, *params):
    """Runs one statement and returns its rows."""
    stmt, tail = conn.prepare(sql)
    assert tail.strip() == ""
    try:
        for i, value in enumerate(params, start=1):
            stmt.bind(i, value)
        rows = []
        while stmt.step():
            rows.append(stmt.row())
        return rows
    finally:
        stmt.finalize()


@pytest.fixture
def conn():
    c = connect()
    yield c
    c.close()


@pytest.mark.parametrize(
    "value",
    [0, -1, 2**63 - 1, -(2**63), 1.5, -0.0, "", "text", "юникод 😀", b"", b"\x00\xffblob", None],
)
def test_values_round_trip(conn, value):
    assert run(conn, "SELECT ?", value) == [(value,)]


def test_buffers_bind_as_blobs(conn):
    assert run(conn, "SELECT ?", bytearray(b"ab")) == [(b"ab",)]
    assert run(conn, "SELECT ?", memoryview(b"xyz")[1:]) == [(b"yz",)]


def test_bool_binds_as_integer(conn):
    assert run(conn, "SELECT ?, ?", True, False) == [(1, 0)]


def test_int_too_large_raises_overflow(conn):
    stmt, _ = conn.prepare("SELECT ?")
    with pytest.raises(OverflowError, match="too large to convert to SQLite INTEGER"):
        stmt.bind(1, 2**63)
    stmt.finalize()


def test_unsupported_type_raises_type_error(conn):
    stmt, _ = conn.prepare("SELECT ?")
    with pytest.raises(TypeError, match="type 'list' is not supported"):
        stmt.bind(1, [1])
    stmt.finalize()


def test_bind_index_out_of_range(conn):
    stmt, _ = conn.prepare("SELECT ?")
    assert stmt.parameter_count() == 1
    for index in (0, 2):
        with pytest.raises(_sqlio.Error) as info:
            stmt.bind(index, 1)
        assert info.value.sqlite_errorcode == 25  # SQLITE_RANGE
    stmt.finalize()


def test_prepare_returns_the_tail(conn):
    stmt, tail = conn.prepare("SELECT 1; SELECT 2")
    assert tail == " SELECT 2"
    assert stmt.step() and stmt.row() == (1,)
    stmt.finalize()


def test_prepare_tail_after_non_ascii(conn):
    stmt, tail = conn.prepare("SELECT 'ж😀'; SELECT 'ы'")
    assert tail == " SELECT 'ы'"
    stmt.finalize()


@pytest.mark.parametrize("sql", ["", "   ", "-- only a comment"])
def test_prepare_without_a_statement(conn, sql):
    stmt, tail = conn.prepare(sql)
    assert stmt is None
    assert tail == ""


def test_errors_carry_extended_codes(conn):
    with pytest.raises(_sqlio.Error, match="syntax error") as info:
        conn.prepare("SELEC 1")
    assert info.value.sqlite_errorcode == 1
    run(conn, "CREATE TABLE t(id INTEGER PRIMARY KEY)")
    run(conn, "INSERT INTO t VALUES (1)")
    with pytest.raises(_sqlio.Error) as info:
        run(conn, "INSERT INTO t VALUES (1)")
    assert info.value.sqlite_errorcode == 1555  # SQLITE_CONSTRAINT_PRIMARYKEY


def test_connect_error(tmp_path):
    with pytest.raises(_sqlio.Error) as info:
        _sqlio.connect(str(tmp_path / "missing.db"), _sqlio.OPEN_READWRITE, 0)
    assert info.value.sqlite_errorcode & 0xFF == 14  # SQLITE_CANTOPEN


def test_columns_and_state(conn):
    run(conn, "CREATE TABLE t(a, b)")
    stmt, _ = conn.prepare("SELECT a AS first, b FROM t")
    assert stmt.column_count() == 2
    assert stmt.column_names() == ("first", "b")
    assert stmt.readonly()
    stmt.finalize()
    assert conn.autocommit()
    run(conn, "BEGIN")
    run(conn, "INSERT INTO t VALUES (1, 2), (3, 4)")
    assert not conn.autocommit()
    assert conn.txn_state() == _sqlio.TXN_WRITE
    assert conn.changes() == 2
    assert conn.total_changes() == 2
    assert conn.last_insert_rowid() == 2
    run(conn, "COMMIT")
    assert conn.txn_state() == _sqlio.TXN_NONE
    assert not conn.readonly()


def test_reset_keeps_bindings(conn):
    stmt, _ = conn.prepare("SELECT ?")
    stmt.bind(1, "kept")
    assert stmt.step()
    stmt.reset()
    assert stmt.step() and stmt.row() == ("kept",)
    stmt.clear_bindings()
    stmt.reset()
    assert stmt.step() and stmt.row() == (None,)
    stmt.finalize()


def test_statement_keeps_its_connection_alive():
    stmt, _ = connect().prepare("SELECT 42")
    gc.collect()
    assert stmt.step() and stmt.row() == (42,)
    stmt.finalize()


def test_close_with_open_statements(conn):
    stmt, _ = conn.prepare("SELECT 1")
    conn.close()
    with pytest.raises(_sqlio.Error, match="closed database"):
        stmt.step()
    with pytest.raises(_sqlio.Error, match="closed database"):
        conn.prepare("SELECT 1")
    stmt.finalize()  # allowed after close; lets the close finish
    stmt.finalize()
    conn.close()  # twice is no error


def test_finalized_statement_refuses(conn):
    stmt, _ = conn.prepare("SELECT 1")
    stmt.finalize()
    with pytest.raises(_sqlio.Error, match="finalized statement") as info:
        stmt.step()
    assert info.value.sqlite_errorcode == 21


def test_interrupt_after_close(conn):
    conn.close()
    with pytest.raises(_sqlio.Error, match="closed database"):
        conn.interrupt()


def test_types_cannot_be_instantiated():
    with pytest.raises(TypeError):
        _sqlio.Connection()
    with pytest.raises(TypeError):
        _sqlio.Statement()


def test_bound_values_are_released(conn):
    text = "".join(["held ", "text"])  # a fresh object
    blob = bytes(range(10))
    before = sys.getrefcount(text), sys.getrefcount(blob)
    stmt, _ = conn.prepare("SELECT ?, ?")
    stmt.bind(1, text)
    stmt.bind(2, blob)
    assert sys.getrefcount(text) > before[0]
    assert sys.getrefcount(blob) == before[1]  # a BLOB is copied, not held
    stmt.clear_bindings()
    assert (sys.getrefcount(text), sys.getrefcount(blob)) == before
    stmt.bind(1, text)
    stmt.bind(1, None)  # rebinding releases the old value
    stmt.bind(2, blob)
    stmt.finalize()
    assert (sys.getrefcount(text), sys.getrefcount(blob)) == before


def test_a_bound_bytearray_is_copied(conn):
    # As sqlite3's SQLITE_TRANSIENT: the bytearray is free to change at once.
    data = bytearray(b"abc")
    stmt, _ = conn.prepare("SELECT ?")
    stmt.bind(1, data)
    data.extend(b"d")
    data[0] = ord("z")
    assert stmt.step() is True
    assert stmt.row(False) == (b"abc",)
    stmt.finalize()


@pytest.fixture(scope="module")
def big():
    """A connection whose `INSERT INTO t SELECT a FROM t` runs for a second or more."""
    c = connect()
    run(c, "CREATE TABLE t(a)")
    run(c, "BEGIN")
    stmt, _ = c.prepare("INSERT INTO t VALUES (?)")
    for i in range(200_000):
        stmt.bind(1, i)
        stmt.step()
        stmt.reset()
    stmt.finalize()
    run(c, "COMMIT")
    yield c
    c.close()


LONG_QUERY = "INSERT INTO t SELECT a FROM t"  # interrupted, so t keeps its rows


def in_use(conn):
    """Whether another thread is inside the connection."""
    try:
        conn.changes()
    except _sqlio.Error as e:
        assert "in use by another thread" in str(e)
        return True
    return False


class LongStep:
    """LONG_QUERY stepping in a thread, until stop() interrupts it."""

    def __init__(self, conn):
        self.conn = conn
        self.stmt, _ = conn.prepare(LONG_QUERY)
        self.errors = []
        self.thread = threading.Thread(target=self._run)
        self.thread.start()
        deadline = time.monotonic() + 10
        while not in_use(conn):  # inside the connection, so an interrupt is not lost
            assert self.thread.is_alive(), "the step ended before it was seen running"
            assert time.monotonic() < deadline
            time.sleep(0.001)

    def _run(self):
        try:
            self.stmt.step()
        except _sqlio.Error as e:
            self.errors.append(e.sqlite_errorcode)

    def stop(self):
        # An interrupt that lands before the engine starts the statement is
        # cleared by it, so repeat until the thread is done.
        while self.thread.is_alive():
            self.conn.interrupt()
            self.thread.join(0.05)
        self.stmt.finalize()
        return self.errors


def test_step_releases_the_gil_and_interrupt_stops_it(big):
    step = LongStep(big)
    try:
        ticks = 0
        deadline = time.monotonic() + 0.1
        while time.monotonic() < deadline:  # runs only if step let the GIL go
            ticks += 1
            time.sleep(0.001)
        assert ticks > 10
        assert in_use(big), "the step ended before the interrupt: make the table bigger"
        with pytest.raises(_sqlio.Error, match="in use by another thread") as info:
            big.prepare("SELECT 1")
        assert info.value.sqlite_errorcode == 21
        with pytest.raises(_sqlio.Error, match="in use by another thread"):
            step.stmt.reset()
        with pytest.raises(_sqlio.Error, match="in use by another thread"):
            big.close()
    finally:
        errors = step.stop()
    assert errors == [9]  # SQLITE_INTERRUPT
    assert run(big, "SELECT ?", 1) == [(1,)]


def test_dropping_a_statement_while_another_thread_steps(big):
    text = "".join(["pinned ", "while busy"])
    baseline = sys.getrefcount(text)
    victim, _ = big.prepare("SELECT ?")
    victim.bind(1, text)
    step = LongStep(big)
    try:
        del victim  # queued on the connection, not waited for
        assert sys.getrefcount(text) == baseline + 1  # still pinned: not finalized yet
    finally:
        errors = step.stop()
    assert errors == [9]
    assert sys.getrefcount(text) == baseline  # finalized when the step left
    assert run(big, "SELECT ?", 1) == [(1,)]


def test_a_statement_dropped_inside_a_release_is_queued(conn):
    class Blob(bytearray):
        pass

    text = "".join(["pinned by ", "the other"])
    baseline = sys.getrefcount(text)
    blob = Blob(b"x")
    blob.other, _ = conn.prepare("SELECT ?")  # dropped when blob goes
    blob.other.bind(1, text)
    stmt, _ = conn.prepare("SELECT ?")
    stmt.bind(1, blob)
    del blob
    del stmt  # its finalize releases blob, which drops `other` on the same thread
    assert sys.getrefcount(text) == baseline  # `other` was queued and finalized
    assert run(conn, "SELECT 2") == [(2,)]
    conn.close()


def test_recursive_use_is_refused(conn):
    seen = []

    class Probe:
        def __del__(self):
            try:
                conn.changes()
            except _sqlio.Error as e:
                seen.append((str(e), e.sqlite_errorcode))

    class Text(str):  # a bound str is held (a BLOB is copied)
        pass

    text = Text("x")
    text.probe = Probe()
    stmt, _ = conn.prepare("SELECT ?")
    stmt.bind(1, text)
    del text
    stmt.clear_bindings()  # releases the text inside the call
    assert len(seen) == 1
    assert "recursive use of the connection" in seen[0][0]
    assert seen[0][1] == 21
    stmt.finalize()


def test_dropping_statements_releases_everything():
    conn = connect()
    conn_refs = sys.getrefcount(conn)
    text = "".join(["dropped ", "unfinalized"])
    text_refs = sys.getrefcount(text)
    stmt, _ = conn.prepare("SELECT ?")
    stmt.bind(1, text)
    assert sys.getrefcount(conn) == conn_refs + 1
    del stmt  # no finalize()
    assert sys.getrefcount(text) == text_refs
    assert sys.getrefcount(conn) == conn_refs
    conn.close()


def test_the_module_initializes_once():
    import importlib

    saved = sys.modules.pop("sqlio._sqlio")
    try:
        with pytest.raises(ImportError, match="cannot be initialized twice"):
            importlib.import_module("sqlio._sqlio")
    finally:
        sys.modules["sqlio._sqlio"] = saved
