"""Generated histories and type tables against CPython's sqlite3 (roadmap M5-6).

Each history is a random program of DB-API calls (writes with parameters of
every type, reads, partial fetches, transactions in the legacy and the
autocommit=False modes, executemany, scripts, errors) run through both
``sqlite3`` and ``sqlio``; their traces must be equal. Rows keep explicit
ids: automatically allocated rowids differ by design (SQL spec §9). Engine
errors are compared by class, code and name, their texts differ.
"""

import math
import os
import random
import sqlite3
import sys

import pytest

import sqlio

# sqlio follows SQLite 3.55.0 (the pinned oracle); an older SQLite under this
# Python's sqlite3 differs in places (for one, 3.53 stores -0.0 in an INTEGER
# column as 0). CI runs these tests on a Python whose sqlite3 has 3.55.0 and
# sets SQLIO_REQUIRE_SQLITE_355 so that they cannot silently skip there.
if sqlite3.sqlite_version_info < (3, 55, 0):
    if os.environ.get("SQLIO_REQUIRE_SQLITE_355"):
        raise RuntimeError(f"this sqlite3 has SQLite {sqlite3.sqlite_version}, 3.55.0 is required")
    pytestmark = pytest.mark.skip(reason=f"this sqlite3 has SQLite {sqlite3.sqlite_version}, not 3.55")

SCHEMA = "CREATE TABLE t(id INTEGER PRIMARY KEY, a, b TEXT, c REAL, d INTEGER, e BLOB, f NUMERIC)"


def signature(e):
    code = getattr(e, "sqlite_errorcode", None)
    if code is not None:
        return (type(e).__name__, code, getattr(e, "sqlite_errorname", None))
    return (type(e).__name__, str(e))


def norm(value):
    if isinstance(value, (sqlite3.Cursor, sqlio.Cursor)):
        return "cursor"
    if isinstance(value, float) and math.isnan(value):
        return "nan"
    if isinstance(value, (list, tuple)):
        return type(value)(norm(v) for v in value)
    return value


def random_value(rng):
    kind = rng.randrange(9)
    if kind == 0:
        return None
    if kind == 1:
        return rng.randrange(-5, 6)
    if kind == 2:
        return rng.choice([2**63 - 1, -(2**63), 2**31, -1, 0, 10**12])
    if kind == 3:
        return rng.choice([0.5, -2.25, 1e300, -0.0, 3.0, 1e-300, float("inf")])
    if kind == 4:
        return rng.choice(["", "x", "abc", "12", "1.5", " 7 ", "1e3", "юникод", "a\nb"])
    if kind == 5:
        return rng.choice([b"", b"\x00", b"blob", b"12"])
    if kind == 6:
        return rng.choice([True, False])
    if kind == 7:
        return bytearray(b"ba")
    return rng.choice(["3", "-4", "0x10", "+5", "4.0"])


def history(db, seed, steps, autocommit_mode):
    rng = random.Random(seed)
    trace = []

    def call(label, fn):
        try:
            result = fn()
        except Exception as e:  # noqa: BLE001 - the error is what is compared
            trace.append((label, "raises", signature(e)))
            return None
        trace.append((label, "returns", norm(result)))
        return result

    kwargs = {} if autocommit_mode is None else {"autocommit": autocommit_mode}
    con = db.connect(":memory:", **kwargs)
    con.execute(SCHEMA)
    open_cursor = None
    writes = {0, 1, 2, 3, 4, 9, 10, 11, 13}
    for step in range(steps):
        op = rng.randrange(14)
        ident = rng.randrange(1, 12)
        if op in writes and open_cursor is not None:
            # What a statement still reading sees of its own connection's later
            # writes is undefined in SQLite (sqlio reads its snapshot): read it
            # to the end first (SQL spec §9).
            call(f"{step} drain", open_cursor.fetchall)
            open_cursor = None
        if op <= 2:
            values = (ident,) + tuple(random_value(rng) for _ in range(6))
            cur = call(f"{step} insert", lambda: con.execute("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?, ?)", values))
            if cur is not None:
                trace.append((step, "rowcount", cur.rowcount, "lastrowid", cur.lastrowid))
        elif op == 3:
            column = rng.choice("abcdef")
            value = random_value(rng)
            cur = call(f"{step} update {column}",
                       lambda: con.execute(f"UPDATE t SET {column} = ? WHERE id = ? OR a = ?", (value, ident, value)))
            if cur is not None:
                trace.append((step, "rowcount", cur.rowcount))
        elif op == 4:
            cur = call(f"{step} delete", lambda: con.execute("DELETE FROM t WHERE id = ?", (ident,)))
            if cur is not None:
                trace.append((step, "rowcount", cur.rowcount))
        elif op == 5:
            column = rng.choice("abcdef")
            value = random_value(rng)
            op_sql = rng.choice(["=", "<", ">", "<=", "IS", "IS NOT", "!="])
            call(f"{step} select {column} {op_sql}", lambda: con.execute(
                f"SELECT id, {column}, typeof({column}) FROM t WHERE {column} {op_sql} ? ORDER BY id",
                (value,)).fetchall())
        elif op == 6:
            limit, offset = rng.randrange(-1, 4), rng.randrange(0, 3)
            call(f"{step} page", lambda: con.execute(
                "SELECT id, a FROM t ORDER BY id DESC LIMIT ? OFFSET ?", (limit, offset)).fetchall())
        elif op == 7:
            open_cursor = call(f"{step} open", lambda: con.execute("SELECT id, b FROM t ORDER BY id"))
            if open_cursor is not None:
                call(f"{step} first", open_cursor.fetchone)
        elif op == 8:
            if open_cursor is not None:
                call(f"{step} rest", open_cursor.fetchall)
                open_cursor = None
        elif op == 9:
            call(f"{step} commit", con.commit)
            trace.append((step, "in_transaction", con.in_transaction))
        elif op == 10:
            call(f"{step} rollback", con.rollback)
            trace.append((step, "in_transaction", con.in_transaction))
        elif op == 11:
            rows = [(rng.randrange(20, 30), random_value(rng)) for _ in range(rng.randrange(0, 4))]
            cur = call(f"{step} many", lambda: con.executemany("INSERT INTO t(id, a) VALUES (?, ?)", rows))
            if cur is not None:
                trace.append((step, "rowcount", cur.rowcount))
        elif op == 12:
            call(f"{step} expression", lambda: con.execute(
                "SELECT ? + ?, ? || ?, ? = ?, CAST(? AS INTEGER), CAST(? AS TEXT), CAST(? AS REAL)",
                tuple(random_value(rng) for _ in range(9))).fetchall())
        else:
            call(f"{step} script", lambda: con.executescript(
                f"INSERT INTO t(id, a) VALUES ({40 + step}, 1); UPDATE t SET a = a + 1 WHERE id = {40 + step};"))
        trace.append((step, "in_transaction", con.in_transaction, "total_changes", con.total_changes))
    call("final", lambda: con.execute("SELECT id, a, b, c, d, e, f, typeof(a) FROM t ORDER BY id").fetchall())
    con.close()
    return trace


MODES = [None, False, True]


@pytest.mark.parametrize("mode", MODES, ids=["legacy", "autocommit-false", "autocommit-true"])
@pytest.mark.parametrize("block", range(10))
def test_generated_histories(block, mode):
    if mode is not None and sys.version_info < (3, 12):
        pytest.skip("sqlite3's autocommit came with 3.12")
    for seed in range(block * 10, block * 10 + 10):
        theirs = history(sqlite3, seed, 40, mode)
        ours = history(sqlio, seed, 40, mode)
        for want, got in zip(theirs, ours):
            assert got == want, f"seed {seed}"
        assert len(ours) == len(theirs), f"seed {seed}"


DECLARED = ["", "INTEGER", "INT", "TEXT", "VARCHAR(10)", "REAL", "DOUBLE", "NUMERIC", "DECIMAL(5,2)", "BLOB",
            "BOOLEAN", "DATE", "FLOATING POINT", "CHARINT"]
VALUES = [None, 0, -7, 2**63 - 1, 1.0, 2.5, -0.0, float("inf"), "", "15", "15.0", "1.5e2", " 3", "0x1F", "abc",
          "9223372036854775808", b"", b"\x01\x02", True, bytearray(b"z")]


@pytest.mark.parametrize("declared", DECLARED)
def test_affinity_table(declared):
    def run(db):
        con = db.connect(":memory:")
        con.execute(f"CREATE TABLE t(id INTEGER PRIMARY KEY, v {declared})")
        out = []
        for i, value in enumerate(VALUES):
            con.execute("INSERT INTO t VALUES (?, ?)", (i, value))
        for row in con.execute("SELECT id, v, typeof(v), v = ?, v + 0 FROM t ORDER BY id", (15,)):
            out.append(norm(row))
        con.close()
        return out

    assert run(sqlio) == run(sqlite3)
