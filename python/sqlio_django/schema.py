"""The schema editor of sqlio_django (ADR-0012)."""

from decimal import Decimal

from django.db.backends.sqlite3 import schema as sqlite_schema

import sqlio


class DatabaseSchemaEditor(sqlite_schema.DatabaseSchemaEditor):
    def quote_value(self, value):
        # Django's parent method would run sqlite3.adapt on the result.
        # Match its literal formatting (Django 5.2's quote_value) using only
        # the active driver's registry: an unadaptable value, or an adapter
        # raising ProgrammingError, leaves the value as it is.
        try:
            value = sqlio.adapt(value)
        except sqlio.ProgrammingError:
            pass
        if value is None:
            return "NULL"
        if isinstance(value, bool):
            return str(int(value))
        if isinstance(value, (Decimal, float, int)):
            return str(value)
        if isinstance(value, str):
            return "'" + value.replace("'", "''") + "'"
        if isinstance(value, (bytes, bytearray, memoryview)):
            return "X'" + value.hex() + "'"
        raise ValueError("Cannot quote parameter value %r of type %s" % (value, type(value)))
