"""The schema editor of sqlio_django (ADR-0012)."""

from django.db.backends.sqlite3 import schema as sqlite_schema

import sqlio


class DatabaseSchemaEditor(sqlite_schema.DatabaseSchemaEditor):
    def quote_value(self, value):
        # Django's adapts with the standard library's sqlite3.adapt before
        # quoting; sqlio's adapters (M6-2b) are the ones registered for this
        # backend. Django's then quotes what came out (its sqlite3.adapt of
        # an adapted value finds nothing to do).
        try:
            value = sqlio.adapt(value)
        except sqlio.ProgrammingError:
            pass
        return super().quote_value(value)
