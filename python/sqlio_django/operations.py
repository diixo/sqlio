"""Operations of sqlio_django: Django's SQLite operations, with what read the
standard library's SQLite version decided by sqlio's support (ADR-0012)."""

from django.db.backends.sqlite3 import operations as sqlite_operations


class DatabaseOperations(sqlite_operations.DatabaseOperations):
    def force_group_by(self):
        # Django's SQLite backend adds "GROUP BY TRUE" before SQLite 3.39
        # for a HAVING without GROUP BY; sqlio has neither yet (M6-9), and
        # will follow SQLite 3.55, which needs no workaround.
        return []
