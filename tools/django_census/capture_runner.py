"""A Django test runner that records every statement the suite executes
through Django's SQLite cursor, and the parameter quoting Django runs on
the raw connection when it logs a query (``SELECT QUOTE(?), ...``), with
the test (or class set-up) that ran it (roadmap M6-1). The census output
goes to $SQLIO_CENSUS_OUT (JSON).

Statements are grouped by a normalized form (literals, IN lists and VALUES
rows collapsed); each group keeps one statement as it was executed, a
sample for the classifier.
"""

import atexit
import json
import os
import re
import unittest

from django.db.backends.sqlite3 import base as sqlite_base
from django.db.backends.sqlite3 import operations as sqlite_operations
from django.test import testcases
from django.test.runner import DiscoverRunner

_current = ["<setup>"]  # the test or class whose code runs now
_groups = {}  # normalized SQL -> {"sample": sql, "tests": set}

_STRING = re.compile(r"'(?:[^']|'')*'")
_NUMBER = re.compile(r"(?<![\w\"])-?\d+(?:\.\d+)?(?![\w\"])")
_LIST = re.compile(r"\((?:\s*\?\s*,)+\s*\?\s*\)")
_ROWS = re.compile(r"(\(\?[^()]*\))(?:\s*,\s*\(\?[^()]*\))+")
_SPACE = re.compile(r"\s+")


def normalize(sql):
    sql = _SPACE.sub(" ", sql.strip())
    sql = _STRING.sub("'?'", sql)
    sql = _NUMBER.sub("N", sql)
    sql = _LIST.sub("(?...)", sql)
    return _ROWS.sub(r"\1, ...", sql)


def record(sql):
    group = _groups.get(key := normalize(sql))
    if group is None:
        group = _groups[key] = {"sample": sql, "tests": set()}
    group["tests"].add(_current[0])


_execute = sqlite_base.SQLiteCursorWrapper.execute
_executemany = sqlite_base.SQLiteCursorWrapper.executemany


def execute(self, query, params=None):
    record(query if params is None else self.convert_query(
        query, param_names=list(params) if hasattr(params, "keys") else None))
    return _execute(self, query, params)


def executemany(self, query, param_list):
    param_list = list(param_list)
    first = param_list[0] if param_list else None
    record(self.convert_query(query, param_names=list(first) if hasattr(first, "keys") else None))
    return _executemany(self, query, param_list)


sqlite_base.SQLiteCursorWrapper.execute = execute
sqlite_base.SQLiteCursorWrapper.executemany = executemany

# Logging a query with parameters (assertNumQueries, CaptureQueriesContext)
# quotes them through the raw connection, bypassing the cursor wrapper.
_quote = sqlite_operations.DatabaseOperations._quote_params_for_last_executed_query


def _quote_params(self, params):
    if params and len(params) <= 999:  # Django splits longer lists into such batches
        record("SELECT " + ", ".join(["QUOTE(?)"] * len(params)))
    return _quote(self, params)


sqlite_operations.DatabaseOperations._quote_params_for_last_executed_query = _quote_params

# A test's own set-up (_pre_setup: its savepoint, TransactionTestCase's
# fixtures) runs before startTest; charge it to the test, not to the class.
_setup_and_call = testcases.SimpleTestCase._setup_and_call


def _setup_and_call_recording(self, result, debug=False):
    _current[0] = self.id()
    return _setup_and_call(self, result, debug)


testcases.SimpleTestCase._setup_and_call = _setup_and_call_recording

_class_setup = unittest.suite.TestSuite._handleClassSetUp


def _handle_class_setup(self, test, result):
    cls = test.__class__
    _current[0] = f"{cls.__module__}.{cls.__qualname__} (setUpClass)"
    return _class_setup(self, test, result)


unittest.suite.TestSuite._handleClassSetUp = _handle_class_setup


class _Result(unittest.TextTestResult):
    def startTest(self, test):
        _current[0] = test.id()
        super().startTest(test)


def _dump():
    out = os.environ.get("SQLIO_CENSUS_OUT", "census_capture.json")
    data = {k: {"sample": v["sample"], "tests": sorted(v["tests"])} for k, v in _groups.items()}
    with open(out, "w", encoding="utf-8") as f:
        json.dump(data, f)


atexit.register(_dump)


class CaptureRunner(DiscoverRunner):
    def get_resultclass(self):
        return _Result
