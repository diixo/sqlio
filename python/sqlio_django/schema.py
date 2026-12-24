"""The schema editor of sqlio_django (ADR-0012)."""

from django.db.backends.sqlite3 import schema as sqlite_schema


class DatabaseSchemaEditor(sqlite_schema.DatabaseSchemaEditor):
    # Not yet replaced: quote_value adapts with the standard library's
    # sqlite3.adapt before quoting; it moves to sqlio.adapt with the
    # adapters (M6-2).
    pass
