"""create_function and the built-ins of M6-2, against CPython's sqlite3."""

import os
import sqlite3
import sys
import tempfile

import pytest

import sqlio

MODULES = [sqlite3, sqlio]


def outcome(con, sql, params=()):
    """What a query gives: its rows, or its exception's class and message."""
    try:
        return ("rows", con.execute(sql, params).fetchall())
    except Exception as e:  # noqa: BLE001 - compared below
        return (type(e).__name__, str(e))


def both(setup, sql, params=()):
    results = []
    for mod in MODULES:
        con = mod.connect(":memory:")
        try:
            setup(con)
            results.append(outcome(con, sql, params))
        finally:
            con.close()
    return results


def same(setup, sql, params=()):
    theirs, ours = both(setup, sql, params)
    assert ours == theirs, sql


class Strange:
    pass


RETURNS = [1, -2**63, 2**63 - 1, 2.5, float("inf"), -0.0, "text", "", "a\0b", "€", b"\x00\xff", b"",
           bytearray(b"ba"), memoryview(b"mv"), None, True, False]


@pytest.mark.parametrize("value", RETURNS, ids=repr)
def test_a_return_value_reaches_the_query_as_sqlite3_gives_it(value):
    same(lambda c: c.create_function("give", 0, lambda: value),
         "SELECT give(), typeof(give())")


@pytest.mark.parametrize("value", [2**63, -2**63 - 1, Strange(), [1], {}, 1j],
                         ids=["over", "under", "object", "list", "dict", "complex"])
def test_an_unsupported_return_value_fails_as_in_sqlite3(value):
    same(lambda c: c.create_function("give", 0, lambda: value), "SELECT give()")


def test_arguments_reach_the_function_as_sqlite3_gives_them():
    same(lambda c: c.create_function("kind", -1, lambda *a: repr(a)),
         "SELECT kind(NULL, 1, 2.5, 'x', x'00ff', -0.0, 9223372036854775807)")
    same(lambda c: c.create_function("kind", -1, lambda *a: repr(a)), "SELECT kind(?, ?, ?)",
         (b"blob", "€", 1.5))


def test_an_exception_in_the_function_fails_the_statement():
    same(lambda c: c.create_function("boom", 0, lambda: 1 / 0), "SELECT boom()")


def test_argument_counts():
    def setup(c):
        c.create_function("any", -1, lambda *a: len(a))
        c.create_function("two", 2, lambda a, b: "two")
        c.create_function("any2", -1, lambda *a: "any")
        c.create_function("any2", 2, lambda a, b: "exact")
    same(setup, "SELECT any(), any(1), any(1, 2, 3)")
    same(setup, "SELECT any2(1), any2(1, 2), any2(1, 2, 3)")
    theirs, ours = both(setup, "SELECT two(1)")
    assert ours[0] == theirs[0] == "OperationalError"  # the message names the function in SQLite (NFR-SEC-03)


def test_names_are_case_insensitive_and_override_built_ins():
    def setup(c):
        c.create_function("Lower", 1, lambda x: "mine")
    same(setup, "SELECT LOWER('A'), lower('A'), upper('a')")


@pytest.mark.parametrize("narg", [-2, 1001, 2**31])
def test_registering_an_argument_count_out_of_range_fails(narg):
    # CPython 3.14 checks the count against SQLITE_LIMIT_FUNCTION_ARG itself
    # (ProgrammingError); before, SQLite refuses it ("Error creating function").
    # The message names the connection's limit, which depends on how the
    # SQLite under sqlite3 was built (127 in some): each against its own.
    seen = []
    for mod in MODULES:
        con = mod.connect(":memory:")
        limit = con.getlimit(mod.SQLITE_LIMIT_FUNCTION_ARG)
        with pytest.raises(Exception) as e:
            con.create_function("f", narg, len)
        message = str(e.value).replace(f" and {limit}, ", " and LIMIT, ")
        seen.append((type(e.value).__name__, message))
        con.close()
    assert seen[1] == seen[0]


@pytest.mark.skipif(sys.version_info < (3, 14), reason="CPython 3.14 checks narg against the limit")
def test_an_argument_count_over_the_connections_limit_is_refused_from_314():
    seen = []
    for mod in MODULES:
        con = mod.connect(":memory:")
        con.setlimit(mod.SQLITE_LIMIT_FUNCTION_ARG, 5)
        con.create_function("f", 5, len)
        with pytest.raises(mod.ProgrammingError) as e:
            con.create_function("f", 7, len)
        seen.append(str(e.value))
        con.close()
    assert seen[1] == seen[0] == "'narg' must be between -1 and 5, not 7"


def test_registering_with_a_name_that_is_no_str_is_a_type_error():
    for mod in MODULES:
        con = mod.connect(":memory:")
        with pytest.raises(TypeError):
            con.create_function(1, 1, len)
        con.close()


def test_none_is_registered_and_fails_when_called():
    # CPython does not remove a function given None: it registers None.
    def setup(c):
        c.create_function("f", 1, lambda x: x)
        c.create_function("f", 1, None)
        c.create_function("lower", 1, None)
    same(setup, "SELECT f(1)")
    same(setup, "SELECT lower('A')")


def test_replacing_a_function_while_a_cursor_reads_fails():
    for mod in MODULES:
        con = mod.connect(":memory:")
        con.create_function("f", 1, lambda x: x)
        con.execute("CREATE TABLE t(a)")
        con.executemany("INSERT INTO t VALUES (?)", [(1,), (2,)])
        cur = con.execute("SELECT f(a) FROM t")
        cur.fetchone()  # running: SQLite's statement is active
        with pytest.raises(mod.OperationalError, match="Error creating function"):
            con.create_function("f", 1, lambda x: -x)
        con.create_function("g", 1, lambda x: x)  # a new name is fine
        cur.fetchall()
        con.create_function("f", 1, lambda x: -x)  # done: fine
        assert con.execute("SELECT f(a) FROM t ORDER BY a").fetchall() == [(-1,), (-2,)], mod.__name__
        con.close()


def test_a_new_function_reaches_a_cached_statement():
    for mod in MODULES:
        con = mod.connect(":memory:")
        con.execute("CREATE TABLE t(a)")
        con.execute("INSERT INTO t VALUES (5)")
        con.create_function("f", 1, lambda a: a + 1)
        for sql in ("SELECT f(1)", "SELECT f(a) FROM t"):  # without a table, and with one (its binding is kept)
            first = con.execute(sql).fetchone()[0]
            con.create_function("f", 1, lambda a: a + 100)
            assert con.execute(sql).fetchone()[0] == first + 99, (mod.__name__, sql)  # the same SQL, from the cache
            con.create_function("f", 1, lambda a: a + 1)
        con.close()


def test_callback_tracebacks_go_to_the_unraisable_hook():
    seen = {}
    for mod in MODULES:
        con = mod.connect(":memory:")
        con.create_function("boom", 0, lambda: 1 / 0)
        caught = []
        old = sys.unraisablehook
        sys.unraisablehook = caught.append
        try:
            mod.enable_callback_tracebacks(True)
            with pytest.raises(mod.OperationalError):
                con.execute("SELECT boom()").fetchone()
            mod.enable_callback_tracebacks(False)
            with pytest.raises(mod.OperationalError):
                con.execute("SELECT boom()").fetchone()
        finally:
            sys.unraisablehook = old
            mod.enable_callback_tracebacks(False)
        seen[mod.__name__] = [u.exc_type.__name__ for u in caught]
        con.close()
    assert seen["sqlio"] == seen["sqlite3"] == ["ZeroDivisionError"]


QUOTED = [None, 0, -1, 2**63 - 1, 0.1, 1.0, -0.0, 1e300, float("inf"), float("-inf"), "", "it's", "a\0b",
          b"", b"\x00\xff", 123456789012345678.0, 49.47]


# quote() as SQLite 3.55.0 gives it (older SQLite shows an infinity as Inf,
# where 3.55's %!0.17g gives 9.0e+999): compared with a sqlite3 that has
# 3.55, which CI's python-differential job requires (SQLIO_REQUIRE_SQLITE_355).
if sqlite3.sqlite_version_info < (3, 55, 0) and os.environ.get("SQLIO_REQUIRE_SQLITE_355"):
    raise RuntimeError(f"this sqlite3 has SQLite {sqlite3.sqlite_version}, 3.55.0 is required")


@pytest.mark.skipif(sqlite3.sqlite_version_info < (3, 55, 0), reason="quote() as SQLite 3.55 gives it")
@pytest.mark.parametrize("value", QUOTED, ids=repr)
def test_quote_as_sqlite3(value):
    same(lambda c: None, "SELECT quote(?)", (value,))


def test_compileoption_used():
    # sqlio has no compile-time options: Django then registers its own math
    # functions; SQLite 3.55 under CPython may have them.
    con = sqlio.connect(":memory:")
    assert con.execute("SELECT sqlite_compileoption_used('ENABLE_MATH_FUNCTIONS'), "
                       "sqlite_compileoption_used(NULL)").fetchone() == (0, None)
    con.close()


def test_create_aggregate_is_accepted_until_aggregates_run():
    con = sqlio.connect(":memory:")

    class Sum:
        def __init__(self):
            self.total = 0

        def step(self, v):
            self.total += v

        def finalize(self):
            return self.total
    con.create_aggregate("mysum", 1, Sum)  # registered without error (M6-8b evaluates it)
    with pytest.raises(sqlio.OperationalError):
        con.execute("SELECT mysum(1)").fetchone()
    con.close()


# --- Autocommit retries (ADR-0001, ADR-0008): sqlio only -----------------------------

@pytest.mark.parametrize("deterministic", [True, False])
def test_only_a_deterministic_function_keeps_the_autocommit_retry(deterministic):
    path = os.path.join(tempfile.mkdtemp(prefix="sqlio_fn_"), "retry.db")
    con = sqlio.connect(path, isolation_level=None)
    other = sqlio.connect(path, isolation_level=None)
    con.execute("CREATE TABLE t(a)")
    con.execute("INSERT INTO t VALUES (1)")
    calls = []

    def bump(a):
        if not calls:  # another connection commits to the row meanwhile
            other.execute("UPDATE t SET a = a + 100 WHERE rowid = 1")
        calls.append(a)
        return a + 1

    con.create_function("bump", 1, bump, deterministic=deterministic)
    try:
        if deterministic:
            con.execute("UPDATE t SET a = bump(a) WHERE rowid = 1")
            assert calls == [1, 101]  # run again on the state after the other commit
            assert con.execute("SELECT a FROM t").fetchone() == (102,)
        else:
            with pytest.raises(sqlio.OperationalError) as e:
                con.execute("UPDATE t SET a = bump(a) WHERE rowid = 1")
            assert e.value.sqlite_errorname == "SQLITE_BUSY_SNAPSHOT"
            assert calls == [1]
            assert con.execute("SELECT a FROM t").fetchone() == (101,)
    finally:
        other.close()
        con.close()


# --- From the review of M6-2a ---------------------------------------------------------

def test_exceptions_map_to_sqlite_codes_as_in_cpython():
    # An OverflowError is SQLITE_TOOBIG (DataError), a MemoryError SQLITE_NOMEM
    # (MemoryError), as CPython's set_sqlite_error maps them.
    def overflow():
        raise OverflowError("x")

    def no_memory():
        raise MemoryError()

    def setup(c):
        c.create_function("ovf", 0, overflow)
        c.create_function("mem", 0, no_memory)
        c.create_function("pw", 2, lambda a, b: a ** b)
    for sql in ("SELECT ovf()", "SELECT mem()", "SELECT pw(10.0, 400)"):
        same(setup, sql)


def test_enable_callback_tracebacks_takes_an_int():
    for mod in MODULES:
        with pytest.raises(TypeError):
            mod.enable_callback_tracebacks("x")
        mod.enable_callback_tracebacks(0)


def test_like_operator_uses_registered_function():
    # FR-SQL-05. Exact and variadic definitions, in SQLite's argument order.
    def setup(con):
        con.create_function("like", -1, lambda *args: int(args == ("b", "a", "!")))
        con.create_function("like", 2, lambda pattern, value: int((pattern, value) == ("b", "a")))

    same(setup, "SELECT like('b','a'), 'a' LIKE 'b', 'a' NOT LIKE 'b', 'a' LIKE 'b' ESCAPE '!'")


def test_like_as_a_plain_function():
    # SQLite's like(Y, X [, Z]) is X LIKE Y [ESCAPE Z], with no registration.
    same(lambda con: None,
         "SELECT like('a%', 'abc'), like('b', 'a'), like('a!%', 'a%', '!'), like('A', 'a'), like(NULL, 'a')")
    for mod in MODULES:  # wrong number of arguments (sqlio's message names no function)
        con = mod.connect(":memory:")
        with pytest.raises(mod.OperationalError, match="wrong number of arguments"):
            con.execute("SELECT like('a')")
        con.close()


def test_like_uses_the_override_on_the_next_run_of_a_cached_statement():
    def run(mod):
        con = mod.connect(":memory:")
        try:
            sql = "SELECT 'a' LIKE 'a'"
            cursor = con.execute(sql)
            with pytest.raises(mod.OperationalError):
                con.create_function("like", 2, lambda p, s: 0)
            assert cursor.fetchall() == [(1,)]
            con.create_function("like", 2, lambda p, s: 0)
            assert con.execute(sql).fetchall() == [(0,)]
            assert con.execute("SELECT like('a','a')").fetchall() == [(0,)]
        finally:
            con.close()

    for mod in MODULES:
        run(mod)


@pytest.mark.parametrize("condition", ["v = f()", "f() IS v", "v = abs(f())"])
def test_volatile_equality_does_not_cancel_order_by(condition):
    # FR-SQL-01. The three rows pass the filter with different sort keys.
    con = sqlio.connect(":memory:")
    try:
        con.execute("CREATE TABLE t(v INTEGER)")
        con.execute("INSERT INTO t VALUES (3),(2),(1)")
        values = iter((3, 2, 1))
        con.create_function("f", 0, lambda: next(values))
        sql = f"SELECT v FROM t WHERE {condition} ORDER BY v LIMIT 2"
        assert con.execute(sql).fetchall() == [(1,), (2,)]
    finally:
        con.close()


def test_volatile_rowid_equality_preserves_descending_order():
    con = sqlio.connect(":memory:")
    try:
        con.execute("CREATE TABLE t(id INTEGER PRIMARY KEY)")
        con.execute("INSERT INTO t VALUES (1),(2),(3)")
        # Both scan directions match ids 1 and 2 with this sequence.
        values = iter((1, 2, 1))
        con.create_function("f", 0, lambda: next(values))
        assert con.execute("SELECT id FROM t WHERE id=f() ORDER BY id DESC").fetchall() == [(2,), (1,)]
    finally:
        con.close()


@pytest.mark.parametrize("reopen", [False, True])
def test_callback_cannot_close_its_connection_before_commit(tmp_path, reopen):
    # FR-PY-01. Failure must reach the engine before it publishes the INSERT.
    path = tmp_path / "callback.db"
    con = sqlio.connect(path, isolation_level=None)
    other = sqlio.connect(path, isolation_level=None)
    try:
        con.execute("CREATE TABLE t(v)")

        def f():
            if reopen:
                con.__init__(":memory:")
            else:
                con.close()
            return 77

        con.create_function("f", 0, f)
        with pytest.raises(sqlio.OperationalError, match="user-defined function raised exception"):
            con.execute("INSERT INTO t VALUES(f())")
        assert other.execute("SELECT * FROM t").fetchall() == []
        assert con.execute("SELECT 42").fetchone() == (42,)
    finally:
        other.close()
        con.close()


def test_a_function_cannot_use_its_own_connection():
    # sqlio refuses a connection's use from inside one of its calls (CPython
    # and SQLite allow it): the function fails.
    con = sqlio.connect(":memory:")
    con.create_function("again", 0, lambda: con.execute("SELECT 1").fetchone()[0])
    with pytest.raises(sqlio.OperationalError, match="user-defined function raised exception"):
        con.execute("SELECT again()").fetchone()
    assert con.execute("SELECT 2").fetchone() == (2,)  # usable after
    con.close()


def test_an_aggregate_hides_a_function_of_its_name_until_aggregates_run():
    con = sqlio.connect(":memory:")

    class Agg:
        def step(self, v):
            pass

        def finalize(self):
            return 0
    con.create_aggregate("lower", 1, Agg)
    with pytest.raises(sqlio.OperationalError, match="aggregate functions are not supported"):
        con.execute("SELECT lower('A')").fetchone()
    # An argument count out of range: CPython 3.14 checks it (ProgrammingError),
    # before 3.14 the engine refuses it.
    expected = sqlio.ProgrammingError if sys.version_info >= (3, 14) else sqlio.OperationalError
    with pytest.raises(expected):
        con.create_aggregate("x", 1001, Agg)
    con.close()
