"""The Django backend sqlio_django (roadmap M6, ADR-0012): what its skeleton
(M6-1) does on what the engine runs today. Skipped where Django is absent."""

import atexit
import os
import pathlib
import re
import shutil
import tempfile

import pytest

django = pytest.importorskip("django")

import sqlio  # noqa: E402

_DIR = tempfile.mkdtemp(prefix="sqlio_django_")
atexit.register(shutil.rmtree, _DIR, ignore_errors=True)

from django.conf import settings  # noqa: E402

if not settings.configured:
    settings.configure(
        DATABASES={
            "default": {
                "ENGINE": "sqlio_django",
                "NAME": os.path.join(_DIR, "default.db"),
            }
        },
        USE_TZ=False,
        INSTALLED_APPS=[],
    )
    django.setup()

from django.core.exceptions import ImproperlyConfigured  # noqa: E402
from django.db import connection, connections, transaction  # noqa: E402

atexit.register(connections.close_all)  # before the directory goes


@pytest.fixture
def table():
    with connection.cursor() as cursor:
        cursor.execute("CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)")
    try:
        yield "t"
    finally:
        with connection.cursor() as cursor:
            cursor.execute("DROP TABLE t")


def test_the_backend_connects_through_sqlio():
    connection.ensure_connection()
    assert isinstance(connection.connection, sqlio.Connection)
    assert connection.vendor == "sqlite"  # Django's SQLite SQL forms (as_sqlite)
    assert connection.display_name == "sqlio"
    assert connection.Database is sqlio.dbapi2


def test_the_version_is_sqlios_and_not_checked_against_sqlites():
    expected = tuple(int(p) for p in sqlio.sqlio_version.split("."))
    assert connection.get_database_version() == expected
    assert connection.features.minimum_database_version is None
    connection.check_database_version_supported()  # would refuse 0.x against SQLite 3.31


def test_feature_flags_follow_what_sqlio_supports():
    features = connection.features
    assert features.can_clone_databases is False
    assert features.can_return_columns_from_insert is False
    assert features.can_return_rows_from_bulk_insert is False
    assert features.can_alter_table_drop_column is False
    assert features.supports_partial_indexes is False
    assert features.supports_expression_indexes is False
    assert features.supports_expression_defaults is False
    assert features.supports_json_field is False  # Django's own probe: no JSON()


def test_group_by_needs_no_workaround_whatever_the_stdlib_sqlite(monkeypatch):
    # Django's SQLite operations add "GROUP BY TRUE" when the standard
    # library's SQLite is older than 3.39; sqlio's backend does not ask it.
    from django.db.backends.sqlite3 import operations as sqlite_operations

    monkeypatch.setattr(sqlite_operations.Database, "sqlite_version_info", (3, 31, 0))
    assert connection.ops.force_group_by() == []


def test_cloning_test_databases_is_refused_clearly():
    with pytest.raises(ImproperlyConfigured, match="--parallel 1"):
        connection.creation._clone_test_db("1", verbosity=0)


def test_placeholders_become_the_drivers_and_values_are_bound(table):
    awkward = "it's 100%% %s ? '%s'"
    with connection.cursor() as cursor:
        cursor.execute("INSERT INTO t(b) VALUES (%s)", [awkward])
        cursor.executemany("INSERT INTO t(b) VALUES (%s)", [["x"], ["y"]])
        cursor.execute("SELECT b FROM t WHERE b LIKE '100%%' OR a > %s ORDER BY a", [0])
        assert [r[0] for r in cursor.fetchall()] == [awkward, "x", "y"]
        cursor.execute("SELECT b FROM t WHERE a = %(id)s", {"id": 2})
        assert cursor.fetchall() == [("x",)]
        cursor.execute("SELECT '100%%', '%s' FROM t WHERE a = 1")  # no parameters: unchanged
        assert cursor.fetchall() == [("100%%", "%s")]
        cursor.execute("SELECT '100%%' = %s FROM t WHERE a = 1", ["100%"])  # with: %% is %
        assert cursor.fetchall() == [(1,)]
        cursor.executemany("INSERT INTO t(b) VALUES (%(b)s)", [{"b": "m1"}, {"b": "m2"}])
        cursor.execute("SELECT b FROM t WHERE b LIKE %s ORDER BY a", ["m%"])
        assert cursor.fetchall() == [("m1",), ("m2",)]


def test_atomic_commits_and_rolls_back(table):
    with transaction.atomic():
        with connection.cursor() as cursor:
            cursor.execute("INSERT INTO t(b) VALUES (%s)", ["kept"])
    with pytest.raises(RuntimeError):
        with transaction.atomic():
            with connection.cursor() as cursor:
                cursor.execute("INSERT INTO t(b) VALUES (%s)", ["dropped"])
            raise RuntimeError
    with connection.cursor() as cursor:
        cursor.execute("SELECT b FROM t ORDER BY a")
        assert cursor.fetchall() == [("kept",)]


def test_djangos_functions_are_registered_on_each_connection():
    # Django's _functions.register (M6-2a): its own functions, and its math
    # functions too, as sqlio reports no ENABLE_MATH_FUNCTIONS.
    with connection.cursor() as cursor:
        cursor.execute("SELECT REVERSE('abc'), MD5('a'), POWER(2, 10), SIGN(-3), "
                       "django_date_extract('year', '2024-05-06')")
        assert cursor.fetchone() == ("cba", "0cc175b9c0f1b6a831c399e269772661", 1024.0, -1, 2024)


def test_dbshell_is_refused():
    with pytest.raises(ImproperlyConfigured, match="dbshell"):
        connection.client.settings_to_cmd_args_env(connection.settings_dict, [])


def test_the_parse_flags_django_passes_are_sqlios():
    import sqlite3

    assert sqlio.PARSE_DECLTYPES == sqlite3.PARSE_DECLTYPES
    assert sqlio.PARSE_COLNAMES == sqlite3.PARSE_COLNAMES


# Every reference of Django's SQLite backend to the standard library's
# sqlite3 or to its driver module (ADR-0012), and how sqlio_django meets it.
# A new one fails the test, so it gets an answer before it bites.
DJANGO_SQLITE_REFERENCES = {
    ("base.py", "from sqlite3 import dbapi2"): "DatabaseWrapper.Database = sqlio.dbapi2",
    ("base.py", "Database.connect"): "get_new_connection overridden",
    ("base.py", "Database.Cursor"): "SQLioCursorWrapper on sqlio.Cursor",
    ("base.py", "Database.PARSE_DECLTYPES"): "sqlio's constants are equal (test above)",
    ("base.py", "Database.PARSE_COLNAMES"): "sqlio's constants are equal (test above)",
    ("base.py", "Database.register_converter"): "registered on sqlio in M6-2",
    ("base.py", "Database.register_adapter"): "registered on sqlio in M6-2",
    ("base.py", "Database.sqlite_version_info"): "get_database_version overridden",
    ("features.py", "Database.sqlite_version_info"): "the derived flags set in sqlio_django.features",
    ("operations.py", "Database.sqlite_version_info"): "force_group_by overridden",
    ("schema.py", "import sqlite3"): "quote_value: sqlio.adapt in M6-2",
    ("schema.py", "sqlite3.adapt"): "quote_value: sqlio.adapt in M6-2",
    ("schema.py", "sqlite3.ProgrammingError"): "quote_value: sqlio.adapt in M6-2",
    ("creation.py", "import sqlite3"): "cloning, refused (can_clone_databases false)",
    ("creation.py", "sqlite3.connect"): "cloning, refused",
    ("creation.py", "Database.connect"): "cloning, refused",
}


def test_every_reference_of_djangos_backend_to_sqlite3_is_answered():
    import django.db.backends.sqlite3 as sqlite_backend

    found = set()
    for path in sorted(pathlib.Path(sqlite_backend.__file__).parent.glob("*.py")):
        for line in path.read_text(encoding="utf-8").splitlines():
            if line.strip().startswith("#"):
                continue
            for m in re.finditer(r"\bsqlite3\.\w+|\bDatabase\.\w+|import sqlite3\b|from sqlite3 import \w+", line):
                found.add((path.name, m.group(0)))
    assert found - DJANGO_SQLITE_REFERENCES.keys() == set()
