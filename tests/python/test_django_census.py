"""FR-DJ-01. Replaying Django SQL against the current engine."""

import importlib.util
from pathlib import Path

import pytest

import sqlio


@pytest.fixture(scope="module")
def census():
    path = Path(__file__).resolve().parents[2] / "tools" / "django_census" / "classify.py"
    if not path.exists():  # the wheel and sdist tests run without the repository's tools
        pytest.skip("tools/django_census is in the repository only")
    spec = importlib.util.spec_from_file_location("django_census_classify", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_quoted_identifiers_survive_simplification(census):
    groups = {"ddl": {"sample": 'CREATE TABLE "my""table" ("my""col" INTEGER PRIMARY KEY, v TEXT)'}}
    tables = census.simplified_tables(groups)
    con = sqlio.connect(":memory:")
    try:
        con.execute(tables['my"table'])
        assert con.execute('SELECT "my""col" FROM "my""table"').description[0][0] == 'my"col'
    finally:
        con.close()


def test_supported_functions_are_not_reported_as_blockers(census):
    sql = "SELECT quote(1), sqlite_compileoption_used('x'), unsupported_fn(1)"
    con = sqlio.connect(":memory:")
    try:
        assert census.classify(con, sql)[0] == "functions: unsupported_fn"
    finally:
        con.close()
