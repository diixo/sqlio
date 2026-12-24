"""The DB-API layer's own behaviour (roadmap M5-3): what the differential
tests against sqlite3 do not reach."""

import gc
import threading
import time
import warnings

import pytest

import sqlio
from sqlio import _sqlio, dbapi2


def test_module_globals():
    assert (sqlio.apilevel, sqlio.threadsafety, sqlio.paramstyle) == ("2.0", 1, "qmark")
    assert sqlio.LEGACY_TRANSACTION_CONTROL == -1
    assert sqlio.Binary is memoryview
    assert sqlio.connect is dbapi2.connect
    assert sqlio.Error.__module__ == "sqlio"


@pytest.mark.parametrize(
    ("code", "cls"),
    [
        (1, sqlio.OperationalError), (2, sqlio.InternalError), (3, sqlio.OperationalError),
        (4, sqlio.OperationalError), (5, sqlio.OperationalError), (6, sqlio.OperationalError),
        (8, sqlio.OperationalError), (9, sqlio.OperationalError), (10, sqlio.OperationalError),
        (11, sqlio.DatabaseError), (12, sqlio.InternalError), (13, sqlio.OperationalError),
        (14, sqlio.OperationalError), (15, sqlio.OperationalError), (16, sqlio.OperationalError),
        (17, sqlio.OperationalError), (18, sqlio.DataError), (19, sqlio.IntegrityError),
        (20, sqlio.IntegrityError), (21, sqlio.InterfaceError), (22, sqlio.DatabaseError),
        (23, sqlio.DatabaseError), (24, sqlio.DatabaseError), (25, sqlio.InterfaceError),
        (26, sqlio.DatabaseError), (1555, sqlio.IntegrityError), (517, sqlio.OperationalError),
    ],
)
def test_engine_errors_map_as_cpython(code, cls):
    native = _sqlio.Error("message")
    native.sqlite_errorcode = code
    exc = dbapi2._db_error(native)
    assert type(exc) is cls
    assert str(exc) == "message"
    assert exc.sqlite_errorcode == code


def test_nomem_is_memory_error():
    native = _sqlio.Error("out of memory")
    native.sqlite_errorcode = 7
    assert type(dbapi2._db_error(native)) is MemoryError


def test_unclosed_connection_warns_and_rolls_back(tmp_path):
    path = str(tmp_path / "t.db")
    con = sqlio.connect(path, autocommit=False)
    con.execute("CREATE TABLE t(a)")
    con.commit()
    con.execute("INSERT INTO t VALUES (1)")
    with pytest.warns(ResourceWarning, match="unclosed database"):
        del con
        gc.collect()
    con = sqlio.connect(path)
    assert con.execute("SELECT a FROM t").fetchall() == []
    con.close()


def test_closed_connection_does_not_warn():
    con = sqlio.connect(":memory:")
    con.close()
    with warnings.catch_warnings():
        warnings.simplefilter("error")
        del con
        gc.collect()


def test_positional_arguments_warn_as_in_cpython_3_14():
    with warnings.catch_warnings(record=True) as caught:
        warnings.simplefilter("always")
        sqlio.connect(":memory:", 1.0).close()  # connect() and Connection() both warn
        sqlio.Connection(":memory:", 1.0).close()
        sqlio.connect(":memory:", timeout=1.0).close()
    messages = [str(w.message) for w in caught if w.category is DeprecationWarning]
    assert [m.split(" is deprecated")[0] for m in messages] == [
        "Passing more than 1 positional argument to sqlite3.connect()",
        "Passing more than 1 positional argument to _sqlite3.Connection()",
        "Passing more than 1 positional argument to _sqlite3.Connection()",
    ]


@pytest.mark.parametrize("flags", [sqlio.PARSE_DECLTYPES, sqlio.PARSE_COLNAMES])
def test_detect_types_is_not_supported_yet(flags):
    with pytest.raises(sqlio.NotSupportedError, match="detect_types"):
        sqlio.connect(":memory:", detect_types=flags)


def test_reinitializing_a_connection_opens_a_new_database(tmp_path):
    con = sqlio.connect(":memory:")
    con.execute("CREATE TABLE t(a)")
    con.__init__(str(tmp_path / "other.db"))
    assert con.execute("SELECT name FROM sqlite_schema").fetchall() == []
    con.close()


def test_a_large_script_runs_in_one_call():
    # Each statement's tail is not copied again (the loop is native), so a
    # long script costs what its statements cost.
    con = sqlio.connect(":memory:")
    rows = 5_000
    script = "CREATE TABLE t(a); BEGIN;" + "".join(f"INSERT INTO t VALUES ({i});" for i in range(rows))
    con.executescript(script + "COMMIT;")
    assert len(con.execute("SELECT a FROM t").fetchall()) == rows
    con.close()


def test_statements_are_cached_and_evicted():
    con = sqlio.connect(":memory:", cached_statements=2)
    for sql in ("SELECT 1", "SELECT 2", "SELECT 1", "SELECT 3"):
        con.execute(sql).fetchall()
    assert list(con._cache) == ["SELECT 1", "SELECT 3"]
    first = con._cache["SELECT 1"]
    con.execute("SELECT 1").fetchall()
    assert con._cache["SELECT 1"] is first  # reused, not prepared again
    con.close()


def test_a_cursor_reading_after_close_is_refused_and_the_engine_closes():
    con = sqlio.connect(":memory:")
    cur = con.execute("SELECT 1")
    native = con._native
    con.close()
    with pytest.raises(sqlio.ProgrammingError, match="closed database"):
        cur.fetchone()
    del cur
    gc.collect()
    with pytest.raises(_sqlio.Error, match="closed database"):
        native.prepare("SELECT 1")


def test_interrupt_without_a_statement_is_harmless():
    con = sqlio.connect(":memory:")
    con.interrupt()
    assert con.execute("SELECT 1").fetchall() == [(1,)]
    con.close()


def test_isolation_level_names_the_implicit_begin(tmp_path):
    # An implicit BEGIN EXCLUSIVE holds the engine's exclusive-writer token
    # (ADR-0008), so another connection's commit waits for it. (SQLite already
    # refuses the other connection's INSERT; sqlio, being optimistic, waits at
    # its commit: a difference of the engine, spec section 9.)
    path = str(tmp_path / "t.db")
    a = sqlio.connect(path)
    a.execute("CREATE TABLE t(a)")
    a.commit()
    a.isolation_level = "EXCLUSIVE"
    a.execute("UPDATE t SET a = a WHERE 0")
    other = sqlio.connect(path, timeout=0)
    other.execute("INSERT INTO t VALUES (1)")
    with pytest.raises(sqlio.OperationalError) as info:
        other.commit()
    assert info.value.sqlite_errorcode & 0xFF == 5  # SQLITE_BUSY
    a.rollback()
    other.commit()
    assert a.execute("SELECT a FROM t").fetchall() == [(1,)]
    a.close()
    other.close()


def test_re_executing_a_cursor_resets_its_pending_statement():
    # Otherwise the cached statement stays mid-read, and every later run of
    # its SQL prepares a new one beside it.
    con = sqlio.connect(":memory:")
    con.execute("CREATE TABLE t(a)")
    con.executemany("INSERT INTO t VALUES (?)", [(1,), (2,)])
    cur = con.execute("SELECT a FROM t")
    cur.fetchone()
    cached = con._cache["SELECT a FROM t"]
    assert cached.busy
    cur.execute("SELECT 1")
    assert not cached.busy
    assert con.execute("SELECT a FROM t").fetchall() == [(1,), (2,)]
    assert con._cache["SELECT a FROM t"] is cached
    con.close()


def test_a_failed_commit_in_with_rolls_back(tmp_path):
    path = str(tmp_path / "t.db")
    a = sqlio.connect(path)
    a.execute("CREATE TABLE t(a)")
    a.commit()
    a.execute("BEGIN IMMEDIATE")  # holds the exclusive writer
    other = sqlio.connect(path, timeout=0)
    with pytest.raises(sqlio.OperationalError) as info:
        with other:
            other.execute("INSERT INTO t VALUES (1)")
    assert info.value.sqlite_errorcode & 0xFF == 5
    assert not other.in_transaction  # rolled back after the failed commit
    a.rollback()
    assert other.execute("SELECT a FROM t").fetchall() == []
    a.close()
    other.close()


@pytest.fixture(scope="module")
def shared():
    """A connection other threads may use, and a statement on it that runs
    until it is interrupted."""
    con = sqlio.connect(":memory:", check_same_thread=False, isolation_level=None)
    con.execute("CREATE TABLE t(a)")
    con.execute("BEGIN")
    con.executemany("INSERT INTO t VALUES (?)", ((i,) for i in range(100_000)))
    con.execute("COMMIT")
    yield con
    con.close()


def run_long(con):
    errors = []

    def work():
        try:
            con.execute("INSERT INTO t SELECT a FROM t")
        except sqlio.Error as e:
            errors.append(e)

    thread = threading.Thread(target=work)
    thread.start()
    deadline = time.monotonic() + 10
    while True:  # until the worker is inside the engine's step
        try:
            con._native.txn_state()  # refused while another thread is inside
        except _sqlio.Error as e:
            assert "in use by another thread" in str(e)
            break
        assert thread.is_alive() and time.monotonic() < deadline
        time.sleep(0.001)
    return thread, errors


def stop(con, thread):
    """Interrupts until the thread ends (an interrupt that lands before the
    statement starts is cleared by it), bounded."""
    deadline = time.monotonic() + 30
    while thread.is_alive():
        assert time.monotonic() < deadline, "the statement did not stop"
        con.interrupt()
        thread.join(0.05)


def test_another_thread_waits_for_a_shared_connection(shared):
    thread, errors = run_long(shared)
    stopper = threading.Thread(target=stop, args=(shared, thread))
    stopper.start()  # interrupt takes no lock, so it reaches the statement
    changes = shared.total_changes  # waits for the statement: no InterfaceError
    stopper.join(30)
    assert not stopper.is_alive() and not thread.is_alive()
    assert changes >= 0
    # Interrupted, or finished first on a fast machine: never another error.
    assert [e.sqlite_errorcode for e in errors] in ([], [9])


@pytest.mark.parametrize("cached_statements", [128, 0])
def test_threads_sharing_a_connection_wait_for_each_other(cached_statements):
    # Statements dropped in one thread (a cursor's, or one the cache cannot
    # keep) are finalized there, outside the layer's lock; the finalize used
    # to release the GIL while it held the connection, so another thread,
    # holding the layer's lock, entered and failed with "the connection is in
    # use by another thread" (found in M5-10). Every call now waits its turn.
    con = sqlio.connect(":memory:", check_same_thread=False, cached_statements=cached_statements)
    try:
        con.execute("CREATE TABLE v(x)")
        errors = []

        def use(k):
            try:
                for i in range(300):
                    con.execute("INSERT INTO v VALUES (?)", (k * 1000 + i,))
                    con.execute("SELECT x FROM v WHERE x = ?", (i,)).fetchall()
            except Exception as e:  # noqa: BLE001 - reported below
                errors.append(repr(e))

        threads = [threading.Thread(target=use, args=(k,)) for k in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(120)
        assert errors == []
        assert len(con.execute("SELECT x FROM v").fetchall()) == 4 * 300
    finally:
        con.close()


def test_a_wrong_thread_fails_at_once_while_the_owner_works(shared):
    # The owner (this thread) runs a long statement on a connection with
    # check_same_thread=True; another thread's calls fail at once with the
    # thread error, not after the owner's statement (CPython checks the
    # thread before anything else).
    owned = sqlio.connect(":memory:", isolation_level=None)
    owned.execute("CREATE TABLE t(a)")
    owned.execute("BEGIN")
    owned.executemany("INSERT INTO t VALUES (?)", ((i,) for i in range(100_000)))
    owned.execute("COMMIT")
    cur = owned.cursor()
    report = {}

    def other():
        deadline = time.monotonic() + 10
        while owned._lock.acquire(blocking=False):  # until the owner is inside
            owned._lock.release()
            if time.monotonic() > deadline:
                return
            time.sleep(0.001)
        failures = []
        for call in (owned.commit, owned.rollback, owned.cursor,
                     lambda: owned.execute("SELECT 1"), lambda: setattr(owned, "autocommit", True),
                     lambda: cur.execute("SELECT 1"), cur.fetchone, cur.close):
            try:
                call()
            except sqlio.ProgrammingError as e:
                failures.append(str(e).split(".")[0])
        report["failures"] = failures
        free = owned._lock.acquire(blocking=False)
        if free:
            owned._lock.release()
        report["owner busy after"] = not free
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:  # interrupt until the owner is out
            if owned._lock.acquire(blocking=False):
                owned._lock.release()
                return
            owned.interrupt()
            time.sleep(0.01)

    caller = threading.Thread(target=other, daemon=True)
    caller.start()
    try:
        owned.execute("INSERT INTO t SELECT a FROM t")
    except sqlio.OperationalError as e:
        assert e.sqlite_errorcode == 9
    caller.join(30)
    assert not caller.is_alive()
    assert report["failures"] == [
        "SQLite objects created in a thread can only be used in that same thread"] * 8
    assert report["owner busy after"] is True
    owned.close()


def test_interrupt_when_a_close_comes_between_check_and_call():
    # A close from another thread between interrupt()'s check and its call is
    # a race; model it with a check that closes.
    class ClosingCheck(sqlio.Connection):
        def _check_open(self):
            super()._check_open()
            self._native = None

    con = sqlio.connect(":memory:", factory=ClosingCheck)
    con.interrupt()  # the engine connection is read once: no AttributeError
    con.close()


def test_user_code_runs_without_the_connection_lock():
    # A parameters' iterator fed by another thread that uses the connection
    # itself: CPython holds SQLite's mutex only inside its calls, so this
    # works there, and must not deadlock here.
    import queue

    con = sqlio.connect(":memory:", check_same_thread=False)
    con.execute("CREATE TABLE t(a)")
    items = queue.Queue()

    def feeder():
        for i in range(3):
            con.execute("SELECT 1").fetchall()  # needs the connection meanwhile
            items.put((i,))
        items.put(None)

    thread = threading.Thread(target=feeder, daemon=True)
    inserter = threading.Thread(  # a deadlock fails the test instead of hanging it
        target=con.executemany, args=("INSERT INTO t VALUES (?)", iter(items.get, None)),
        daemon=True)
    thread.start()
    inserter.start()
    inserter.join(10)
    thread.join(10)
    assert not inserter.is_alive() and not thread.is_alive(), "deadlocked on the connection"
    con.text_factory = lambda b: con.execute("SELECT 2").fetchone()[0]  # the factory uses it too
    con.execute("INSERT INTO t VALUES ('x')")
    assert con.execute("SELECT a FROM t WHERE a = 'x'").fetchall() == [(2,)]
    assert con.execute("SELECT a FROM t WHERE a < 3 ORDER BY a").fetchall() == [(0,), (1,), (2,)]
    con.close()


def test_connection_signature_and_argument_errors():
    import inspect

    assert list(inspect.signature(sqlio.Connection).parameters)[:2] == ["database", "timeout"]
    with pytest.raises(TypeError, match=r"^Connection\(\) missing 1 required positional argument"):
        sqlio.Connection()
    with pytest.raises(TypeError, match=r"^Connection\(\) got an unexpected keyword argument"):
        sqlio.Connection(":memory:", nope=1)


def test_the_second_warning_of_connect_points_at_the_caller():
    with warnings.catch_warnings(record=True) as caught:
        warnings.simplefilter("always")
        sqlio.connect(":memory:", 1.0).close()
    assert [w.filename for w in caught] == [__file__, __file__]


def test_interrupt_racing_close_never_raises_attribute_error():
    for _ in range(200):
        con = sqlio.connect(":memory:", check_same_thread=False)
        closer = threading.Thread(target=con.close)
        closer.start()
        try:
            con.interrupt()
        except sqlio.ProgrammingError:
            pass  # closed first: the DB-API's error
        closer.join(5)


def test_a_cursor_dropped_while_another_thread_works_never_waits(shared):
    cur = shared.execute("SELECT a FROM t")
    cached = shared._cache["SELECT a FROM t"]
    thread, errors = run_long(shared)
    try:
        started = time.monotonic()
        del cur  # the lock is held: marked, not waited for
        assert time.monotonic() - started < 1
        assert cached.busy and cached.orphaned
    finally:
        while thread.is_alive():
            shared.interrupt()
            thread.join(0.05)
    # Its SQL first: taking it from the cache resets it, and only then does
    # the connection have no active statement, which clears the interrupts
    # (as SQLite clears them).
    assert len(shared.execute("SELECT a FROM t").fetchmany(3)) == 3
    assert not cached.orphaned
    assert shared.execute("SELECT a FROM t LIMIT 2").fetchall() == [(0,), (1,)]


def test_a_cursor_dropped_inside_a_native_call_is_reset_later():
    # The cursor goes while a bind releases the value that held it, inside
    # the engine call: its reset is refused there (recursive use), so its
    # statement is marked and reset when its SQL is next run.
    con = sqlio.connect(":memory:")
    con.execute("CREATE TABLE t(a)")
    con.executemany("INSERT INTO t VALUES (?)", [(1,), (2,)])

    class Blob(bytearray):
        pass

    blob = Blob(b"x")
    blob.cursor = con.execute("SELECT a FROM t")  # one row read, one pending
    cached = con._cache["SELECT a FROM t"]
    holder = con.cursor()
    holder.execute("SELECT ?", (blob,))
    del blob
    holder.execute("SELECT ?", (1,))  # the rebind lets the blob, and its cursor, go
    assert cached.busy and cached.orphaned
    assert con.execute("SELECT a FROM t").fetchall() == [(1,), (2,)]
    assert con._cache["SELECT a FROM t"] is cached
    assert not cached.busy and not cached.orphaned
    con.close()


def test_executemany_keeps_its_statement_reserved_while_user_code_runs():
    con = sqlio.connect(":memory:")
    con.execute("CREATE TABLE t(a)")
    sql = "INSERT INTO t VALUES (?)"
    seen = []

    def rows():
        for i in range(3):
            stmt = con._cache.get(sql)
            seen.append(stmt is not None and stmt.busy)  # reserved between runs
            con.execute(sql, (100 + i,))  # the same SQL meanwhile: another statement
            yield (i,)

    cur = con.executemany(sql, rows())
    assert seen == [True, True, True]
    assert cur.rowcount == 3
    assert not con._cache[sql].busy  # released at the end
    assert sorted(r[0] for r in con.execute("SELECT a FROM t").fetchall()) == [0, 1, 2, 100, 101, 102]
    con.close()


@pytest.mark.parametrize(
    ("sql", "complete"),
    [
        ("SELECT 1; -- a comment to the end", False),  # SQLite 3.55: an open comment is incomplete
        ("SELECT 1; -- a comment\n", True),
        ("SELECT 1; /* open", False),
        ("SELECT 'open;", False),
        ("CREATE TRIGGER x AFTER INSERT ON t BEGIN SELECT 1; END; ", True),
    ],
)
def test_complete_statement_follows_sqlite_3_55(sql, complete):
    assert sqlio.complete_statement(sql) is complete


def test_native_parameter_names():
    con = sqlio.connect(":memory:")
    stmt, _ = con._native.prepare("SELECT :a, ?, @b, :a, ?5")
    assert stmt.parameter_count() == 5
    assert [stmt.parameter_name(i) for i in range(0, 7)] == [None, ":a", None, "@b", None, "?5", None]
    assert stmt.parameter_name(2**40) is None
    stmt.finalize()
    with pytest.raises(_sqlio.Error, match="finalized"):
        stmt.parameter_name(1)
    assert _sqlio.complete("SELECT 1;") is True and _sqlio.complete("SELECT 1") is False
    con.close()


def test_parameter_lookup_runs_without_the_connection_lock():
    # A __missing__ that needs the connection from another thread: CPython
    # holds SQLite's mutex only inside each bind, so this works there.
    con = sqlio.connect(":memory:", check_same_thread=False)

    class FromAnotherThread(dict):
        def __missing__(self, key):
            out = []
            worker = threading.Thread(target=lambda: out.append(con.execute("SELECT 41 + 1").fetchone()[0]))
            worker.start()
            worker.join(10)
            assert not worker.is_alive(), "deadlocked on the connection"
            return out[0]

    result = []
    runner = threading.Thread(  # a deadlock fails the test instead of hanging it
        target=lambda: result.append(con.execute("SELECT :answer", FromAnotherThread()).fetchall()),
        daemon=True)
    runner.start()
    runner.join(20)
    assert not runner.is_alive(), "deadlocked on the connection"
    assert result == [[(42,)]]
    con.close()


def test_a_close_between_two_sections_of_a_call_is_a_programming_error():
    # User code runs between the sections of a call that hold the connection's
    # lock; a close there (here from that code itself) leaves the rest of the
    # call a closed database: the DB-API's error, never another (M5-7).
    con = sqlio.connect(":memory:", check_same_thread=False)
    con.execute("CREATE TABLE t(a)")

    def rows():
        yield (1,)
        con.close()
        yield (2,)

    with pytest.raises(sqlio.ProgrammingError, match="closed database"):
        con.executemany("INSERT INTO t VALUES (?)", rows())

    con = sqlio.connect(":memory:", check_same_thread=False)
    con.execute("CREATE TABLE t(a)")
    con.executemany("INSERT INTO t VALUES (?)", [("x",), ("y",)])
    cur = con.execute("SELECT a FROM t")
    con.text_factory = lambda b: (con.close(), b.decode())[1]
    with pytest.raises(sqlio.ProgrammingError, match="closed database"):
        cur.fetchall()
