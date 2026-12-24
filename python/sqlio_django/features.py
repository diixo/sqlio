"""Feature flags by what sqlio supports, not by an SQLite version (ADR-0012)."""

from django.db.backends.sqlite3 import features as sqlite_features
from django.utils.functional import cached_property


class DatabaseFeatures(sqlite_features.DatabaseFeatures):
    # Django compares get_database_version() with this on every connection;
    # sqlio's version is not SQLite's.
    minimum_database_version = None

    # Cloning test databases needs a second process (M8) or backup() (M9).
    can_clone_databases = False

    # Derived from sqlite_version_info in Django's SQLite backend: set by
    # what sqlio supports (RETURNING, M6-10; DROP COLUMN, M6-7).
    can_alter_table_drop_column = False

    # ADR-0011: expression and partial indexes are not supported in M6.
    supports_partial_indexes = False
    supports_expression_indexes = False

    # Defaults that are expressions (Django's db_default with a function,
    # such as Now(), which is STRFTIME on SQLite) need DEFAULT (M6-4) and
    # the functions they call; until then Django leaves such models out
    # rather than fail creating the test databases.
    supports_expression_defaults = False

    @cached_property
    def can_return_columns_from_insert(self):
        return False
