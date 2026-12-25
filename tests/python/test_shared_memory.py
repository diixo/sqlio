"""Named shared in-memory databases (M6-2c), against CPython's sqlite3:
every connection of the process opening ``file:<name>?mode=memory&cache=shared``
with ``uri=True`` shares one database, gone with the last of them."""

import sqlite3
import threading

import pytest

import sqlio

MODULES = [sqlite3, sqlio]


def outcome(con, sql):
    try:
        return con.execute(sql).fetchall()
    except Exception as e:  # noqa: BLE001 - compared below
        return (type(e).__name__, str(e).split(":")[0])  # sqlio's messages are fixed texts, without names


def scenario(mod):
    shared = "file:pyshared?mode=memory&cache=shared"
    a = mod.connect(shared, uri=True)
    b = mod.connect(shared, uri=True)
    other = mod.connect("file:pyother?mode=memory&cache=shared", uri=True)
    private = mod.connect("file:pyshared?mode=memory", uri=True)
    a.execute("CREATE TABLE t(a)")
    a.execute("INSERT INTO t VALUES (1)")
    a.commit()
    out = [outcome(b, "SELECT a FROM t"), outcome(other, "SELECT a FROM t"), outcome(private, "SELECT a FROM t")]
    a.close()
    out.append(outcome(b, "SELECT a FROM t"))
    b.close()
    again = mod.connect(shared, uri=True)
    out.append(outcome(again, "SELECT a FROM t"))
    for con in (again, other, private):
        con.close()
    return out


def test_a_named_shared_database_as_sqlite3():
    assert scenario(sqlio) == scenario(sqlite3)


def test_threads_write_through_their_own_connections():
    # One connection per thread, as Django's test client and request threads
    # use a shared test database; sqlio's transactions run concurrently.
    name = "file:pythreads?mode=memory&cache=shared"
    keeper = sqlio.connect(name, uri=True)
    keeper.execute("CREATE TABLE t(thread, i)")
    keeper.commit()
    errors = []

    def work(n):
        try:
            con = sqlio.connect(name, uri=True)
            for i in range(50):
                with con:
                    con.execute("INSERT INTO t VALUES (?, ?)", (n, i))
            con.close()
        except Exception as e:  # noqa: BLE001 - reported below
            errors.append(e)

    threads = [threading.Thread(target=work, args=(n,)) for n in range(8)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(60)
    assert not any(t.is_alive() for t in threads)
    assert errors == []
    assert keeper.execute("SELECT thread, i FROM t ORDER BY thread, i").fetchall() == [
        (n, i) for n in range(8) for i in range(50)]
    keeper.close()


@pytest.mark.parametrize("mod", MODULES)
def test_a_file_with_shared_cache(mod, tmp_path):
    # sqlite3 opens one in SQLite's shared-cache mode; sqlio refuses it (its
    # connections to a file share the engine anyway, under MVCC).
    uri = f"file:{(tmp_path / 'f.db').as_posix()}?cache=shared"
    if mod is sqlite3:
        mod.connect(uri, uri=True).close()
    else:
        with pytest.raises(sqlio.OperationalError, match="shared cache is not supported for a file"):
            mod.connect(uri, uri=True)
