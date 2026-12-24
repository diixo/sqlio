"""Concurrency, the GIL and object lifetimes through the DB-API (roadmap M5-7).

- Threads with their own connections write at once, retrying conflicts as a
  SQLite application retries SQLITE_BUSY_SNAPSHOT; no update is lost.
- Other Python threads run while a connection is in a long native call.
- Objects stay alive while work on them is in flight in another thread.
- An interrupt from another thread stops a statement.
- A commit whose outcome is unknown (a failed WAL sync) is never reported as
  a success (needs a build with the engine's test points: the CI job under
  ASan builds one; elsewhere that test skips).

Every wait is bounded, and every thread is joined, so that a regression fails
a test instead of hanging the run.
"""

import gc
import os
import random
import threading
import time

import pytest

import sqlio
from sqlio import _sqlio

JOIN = 60  # seconds: a bound no healthy run comes near


def join_all(threads):
    for thread in threads:
        thread.join(JOIN)
    assert not any(thread.is_alive() for thread in threads), "a thread did not finish"


def retrying(con, work):
    """Runs work() in a transaction until it commits, as an application
    retries SQLITE_BUSY_SNAPSHOT (a conflict) and SQLITE_BUSY: with a random,
    growing pause, so that writers of one hot row do not keep meeting (an
    immediate retry can lose to the others many times, more so on a slow,
    loaded machine where each transaction spans several GIL switches)."""
    deadline = time.monotonic() + JOIN
    rng = random.Random()
    attempt = 0
    while True:
        try:
            con.execute("BEGIN")
            work()
            con.execute("COMMIT")
            return attempt
        except sqlio.OperationalError as e:
            if e.sqlite_errorcode not in (5, 517):  # SQLITE_BUSY, SQLITE_BUSY_SNAPSHOT
                raise
            if con.in_transaction:
                con.execute("ROLLBACK")
        attempt += 1
        assert time.monotonic() < deadline, f"no commit in {JOIN} s ({attempt} attempts)"
        time.sleep(rng.uniform(0, min(0.05, 0.0005 * 2 ** min(attempt, 10))))


# --- Concurrent writers --------------------------------------------------------------

@pytest.mark.parametrize("threads", [2, 4, 8])
def test_writers_with_their_own_connections_lose_nothing(tmp_path, threads):
    path = str(tmp_path / "w.db")
    setup = sqlio.connect(path, isolation_level=None)
    setup.execute("CREATE TABLE own(id INTEGER PRIMARY KEY, n)")
    setup.execute("CREATE TABLE shared(id INTEGER PRIMARY KEY, n)")
    setup.execute("CREATE TABLE log(id INTEGER PRIMARY KEY, writer, i)")
    setup.executemany("INSERT INTO own VALUES (?, 0)", [(i,) for i in range(threads)])
    setup.execute("INSERT INTO shared VALUES (1, 0)")
    rounds = 30
    errors, retries = [], []

    def writer(w):
        con = sqlio.connect(path, isolation_level=None, timeout=30)
        try:
            for i in range(rounds):
                def work():
                    (own,) = con.execute("SELECT n FROM own WHERE id = ?", (w,)).fetchone()
                    con.execute("UPDATE own SET n = ? WHERE id = ?", (own + 1, w))
                    (shared,) = con.execute("SELECT n FROM shared WHERE id = 1").fetchone()
                    con.execute("UPDATE shared SET n = ? WHERE id = 1", (shared + 1,))  # the hot row
                    con.execute("INSERT INTO log(id, writer, i) VALUES (?, ?, ?)", (w * 1000 + i, w, i))
                retries.append(retrying(con, work))
        except Exception as e:  # noqa: BLE001 - reported by the main thread
            errors.append(e)
        finally:
            con.close()

    workers = [threading.Thread(target=writer, args=(w,)) for w in range(threads)]
    for thread in workers:
        thread.start()
    join_all(workers)
    assert errors == []
    assert setup.execute("SELECT id, n FROM own ORDER BY id").fetchall() == [(w, rounds) for w in range(threads)]
    assert setup.execute("SELECT n FROM shared").fetchone() == (threads * rounds,)  # no lost update
    assert len(setup.execute("SELECT id FROM log").fetchall()) == threads * rounds
    setup.close()


def test_writers_to_disjoint_rows_never_conflict(tmp_path):
    path = str(tmp_path / "d.db")
    setup = sqlio.connect(path, isolation_level=None)
    setup.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, n)")
    setup.executemany("INSERT INTO t VALUES (?, 0)", [(i,) for i in range(4)])
    errors, retries = [], []

    def writer(w):
        con = sqlio.connect(path, isolation_level=None, timeout=30)
        try:
            for _ in range(50):
                retries.append(retrying(con, lambda: con.execute("UPDATE t SET n = n + 1 WHERE id = ?", (w,))))
        except Exception as e:  # noqa: BLE001
            errors.append(e)
        finally:
            con.close()

    workers = [threading.Thread(target=writer, args=(w,)) for w in range(4)]
    for thread in workers:
        thread.start()
    join_all(workers)
    assert errors == []
    assert setup.execute("SELECT n FROM t ORDER BY id").fetchall() == [(50,)] * 4
    assert sum(retries) == 0  # point writes to different rows: nothing to validate against
    setup.close()


# --- The GIL during long native calls --------------------------------------------------

class Ticker:
    """Counts while it can take the GIL, in its own thread."""

    def __init__(self):
        self.ticks = 0
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)

    def _run(self):
        while not self._stop.is_set():
            self.ticks += 1
            time.sleep(0.0005)

    def __enter__(self):
        self._thread.start()
        time.sleep(0.01)
        self.ticks = 0
        return self

    def __exit__(self, *exc):
        self._stop.set()
        self._thread.join(JOIN)


def ticks_during(call):
    with Ticker() as ticker:
        started = time.perf_counter()
        call()
        elapsed = time.perf_counter() - started
    return ticker.ticks, elapsed


def test_other_threads_run_during_a_long_script():
    con = sqlio.connect(":memory:")
    script = "CREATE TABLE t(a); BEGIN;" + "".join(f"INSERT INTO t VALUES ({i});" for i in range(30_000)) + "COMMIT;"
    ticks, elapsed = ticks_during(lambda: con.executescript(script))
    if elapsed < 0.05:
        pytest.skip("too fast to tell on this machine")
    assert ticks > 10  # the GIL was released around the engine's work (a held one gives 1 to 3)
    con.close()


def test_other_threads_run_during_a_long_prepare():
    con = sqlio.connect(":memory:")
    sql = "SELECT 1 WHERE 0 IN (" + ", ".join(str(i) for i in range(1, 300_000)) + ")"  # flat: no depth limit
    ticks, elapsed = ticks_during(lambda: con.execute(sql).fetchall())
    if elapsed < 0.05:
        pytest.skip("too fast to tell on this machine")
    assert ticks > 10
    con.close()




# --- Lifetimes ------------------------------------------------------------------------

@pytest.mark.filterwarnings("ignore:unclosed database:ResourceWarning")  # dropped on purpose
def test_a_cursor_read_in_another_thread_outlives_every_other_reference():
    con = sqlio.connect(":memory:", check_same_thread=False)
    con.execute("CREATE TABLE t(a)")
    con.executemany("INSERT INTO t VALUES (?)", [(i,) for i in range(5000)])
    cur = con.execute("SELECT a FROM t")
    started, go = threading.Event(), threading.Event()
    result = []

    def reader(cursor):
        started.set()
        go.wait(JOIN)
        result.append(len(cursor.fetchall()))

    thread = threading.Thread(target=reader, args=(cur,))
    thread.start()
    started.wait(JOIN)
    del cur, con  # the reader's cursor keeps its connection, and both keep the engine's
    gc.collect()
    go.set()
    join_all([thread])
    assert result == [5000]


def test_close_from_another_thread_waits_for_a_running_statement():
    con = sqlio.connect(":memory:", check_same_thread=False, isolation_level=None)
    con.execute("CREATE TABLE t(a)")
    con.execute("BEGIN")
    con.executemany("INSERT INTO t VALUES (?)", ((i,) for i in range(100_000)))
    con.execute("COMMIT")
    outcome = []

    def long_write():
        try:
            con.execute("INSERT INTO t SELECT a FROM t")
            outcome.append("done")
        except sqlio.Error as e:
            outcome.append(type(e).__name__)

    worker = threading.Thread(target=long_write)
    worker.start()
    deadline = time.monotonic() + 10
    while True:  # until the worker is inside the engine's step
        try:
            con._native.txn_state()
        except _sqlio.Error:
            break
        assert worker.is_alive() and time.monotonic() < deadline
        time.sleep(0.001)
    closer = threading.Thread(target=con.close)
    closer.start()  # waits for the statement: no crash, no use after free
    join_all([worker, closer])
    # The step ran to its end; the close came before or after the rest of the
    # call, which then finds the connection closed: never a crash, never an
    # error other than the DB-API's.
    assert outcome in (["done"], ["ProgrammingError"])
    with pytest.raises(sqlio.ProgrammingError, match="closed database"):
        con.execute("SELECT 1")


@pytest.mark.filterwarnings("ignore:unclosed database:ResourceWarning")  # dropped on purpose
def test_dropping_connections_and_cursors_in_many_threads():
    errors = []

    def churn(seed):
        try:
            for i in range(200):
                con = sqlio.connect(":memory:")
                con.execute("CREATE TABLE t(a)")
                con.executemany("INSERT INTO t VALUES (?)", [(i,), (seed,)])
                cur = con.execute("SELECT a FROM t")
                cur.fetchone()
                if i % 3 == 0:
                    con.close()  # with a cursor pending
                del cur, con
        except Exception as e:  # noqa: BLE001
            errors.append(e)

    workers = [threading.Thread(target=churn, args=(s,)) for s in range(6)]
    for thread in workers:
        thread.start()
    join_all(workers)
    gc.collect()
    assert errors == []


# --- Interrupts -----------------------------------------------------------------------

def test_interrupt_from_another_thread_stops_an_iteration():
    con = sqlio.connect(":memory:", check_same_thread=False, isolation_level=None)
    con.execute("CREATE TABLE t(a)")
    con.execute("BEGIN")
    con.executemany("INSERT INTO t VALUES (?)", ((i,) for i in range(100_000)))
    con.execute("COMMIT")
    cur = con.execute("SELECT a FROM t WHERE a >= 0")
    seen = 0
    done = threading.Event()

    def stopper():  # only this thread interrupts, again and again until it lands
        while not done.wait(0.005):
            con.interrupt()

    other = threading.Thread(target=stopper)
    other.start()
    try:
        with pytest.raises(sqlio.OperationalError) as info:
            deadline = time.monotonic() + JOIN
            for _ in cur:
                seen += 1
                if seen % 100 == 0:
                    time.sleep(0.0005)  # let the other thread take the GIL
                assert time.monotonic() < deadline
    finally:
        done.set()
        join_all([other])
    assert (info.value.sqlite_errorcode, info.value.sqlite_errorname) == (9, "SQLITE_INTERRUPT")
    assert 0 < seen < 100_000
    assert con.execute("SELECT 1").fetchone() == (1,)  # usable after it
    con.close()


# --- Unknown commit outcomes ----------------------------------------------------------

HAS_HOOK = hasattr(_sqlio, "_test_fail_syncs")
if not HAS_HOOK and os.environ.get("SQLIO_REQUIRE_TEST_POINTS"):
    raise RuntimeError("this build has no _test_fail_syncs: build with SQLIO_TEST_POINTS=ON")
fault_injection = pytest.mark.skipif(not HAS_HOOK, reason="needs a build with the engine's test points")


@pytest.fixture
def failing_syncs():
    yield _sqlio._test_fail_syncs
    _sqlio._test_fail_syncs(0, 0)  # removes the handler


@fault_injection
@pytest.mark.parametrize("how", ["commit", "context manager", "autocommit", "executemany"])
def test_an_unknown_commit_outcome_is_never_a_success(tmp_path, failing_syncs, how):
    path = str(tmp_path / f"{how}.db")
    con = sqlio.connect(path, isolation_level=None if how == "autocommit" else "")
    con.execute("CREATE TABLE t(a)")
    if how != "autocommit":
        con.commit()
    failing_syncs(1)
    with pytest.raises(sqlio.OperationalError) as info:
        if how == "commit":
            con.execute("INSERT INTO t VALUES (1)")
            con.commit()
        elif how == "context manager":
            with con:
                con.execute("INSERT INTO t VALUES (1)")
        elif how == "autocommit":
            con.execute("INSERT INTO t VALUES (1)")
        else:
            con.executemany("INSERT INTO t VALUES (?)", [(1,), (2,)])
            con.commit()
    assert (info.value.sqlite_errorcode, info.value.sqlite_errorname) == (1034, "SQLITE_IOERR_FSYNC")
    # Until the database is opened again, every use says the log failed:
    # nothing claims a success it cannot know.
    for use in (lambda: con.execute("INSERT INTO t VALUES (3)"), lambda: con.execute("SELECT a FROM t").fetchall()):
        with pytest.raises(sqlio.OperationalError) as later:
            use()
        assert later.value.sqlite_errorcode == 10  # SQLITE_IOERR
    con.close()
    gc.collect()
    reopened = sqlio.connect(path)
    rows = reopened.execute("SELECT a FROM t ORDER BY a").fetchall()
    # Either outcome of the transaction, never part of it.
    assert rows in (([], [(1,), (2,)]) if how == "executemany" else ([], [(1,)]))
    reopened.close()


@fault_injection
def test_commits_waiting_on_a_failed_sync_all_fail(tmp_path, failing_syncs):
    # Group commit: the failing sync is held, so the other commits append their
    # frames and wait for it; none of them may then be acknowledged.
    path = str(tmp_path / "g.db")
    setup = sqlio.connect(path, isolation_level=None)
    setup.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, w)")
    setup.close()
    failing_syncs(1, 300)
    outcomes = []
    barrier = threading.Barrier(4)

    def writer(w):
        try:
            con = sqlio.connect(path, isolation_level=None, timeout=30)
            try:
                barrier.wait(JOIN)
                con.execute("INSERT INTO t VALUES (?, ?)", (w, w))
                outcomes.append("ok")
            finally:
                con.close()
        except sqlio.OperationalError as e:
            outcomes.append(e.sqlite_errorcode)
        except Exception as e:  # noqa: BLE001 - recorded, so it fails the test
            outcomes.append(repr(e))

    workers = [threading.Thread(target=writer, args=(w,)) for w in range(4)]
    for thread in workers:
        thread.start()
    join_all(workers)
    assert len(outcomes) == 4
    assert "ok" not in outcomes  # nothing acknowledged on a sync that did not succeed
    assert set(outcomes) <= {1034, 10}  # unknown outcome, or the log known failed
    assert 1034 in outcomes


@fault_injection
def test_other_threads_run_during_a_long_commit(tmp_path, failing_syncs):
    # The commit's sync is held 200 ms (outside the engine's locks): another
    # Python thread runs all that time only if the commit released the GIL.
    con = sqlio.connect(str(tmp_path / "c.db"))
    con.execute("CREATE TABLE t(a)")
    con.commit()
    con.execute("INSERT INTO t VALUES (1)")
    failing_syncs(0, 200)
    ticks, elapsed = ticks_during(con.commit)
    assert elapsed >= 0.2
    assert ticks > 20  # a held GIL would give 1 to 3
    con.close()
