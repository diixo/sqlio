"""Test databases of sqlio_django (ADR-0012)."""

from django.core.exceptions import ImproperlyConfigured
from django.db.backends.sqlite3 import creation as sqlite_creation


class DatabaseCreation(sqlite_creation.DatabaseCreation):
    def _clone_test_db(self, suffix, verbosity, keepdb=False):
        # can_clone_databases is false (features), so Django's runner does
        # not clone by itself; an explicit --parallel N still gets here.
        # Cloning needs a second process (multi-process access is M8).
        raise ImproperlyConfigured(
            "sqlio_django cannot clone test databases: run the tests in one process (--parallel 1)."
        )
