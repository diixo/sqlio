"""The connection and cursor of sqlio_django (ADR-0012)."""

import datetime
import decimal
from collections.abc import Mapping
from itertools import tee

from django.db.backends.sqlite3 import base as sqlite_base
from django.db.backends.sqlite3._functions import register as register_functions
from django.utils.dateparse import parse_date, parse_datetime, parse_time

import sqlio
from sqlio import dbapi2 as Database

from .client import DatabaseClient
from .creation import DatabaseCreation
from .features import DatabaseFeatures
from .operations import DatabaseOperations
from .schema import DatabaseSchemaEditor


# The converters and adapters Django's SQLite backend registers on the
# standard library's sqlite3 at import, registered on sqlio too, with the
# same functions (M6-2b; Django connects with PARSE_DECLTYPES and
# PARSE_COLNAMES).
Database.register_converter("bool", b"1".__eq__)
Database.register_converter("date", sqlite_base.decoder(parse_date))
Database.register_converter("time", sqlite_base.decoder(parse_time))
Database.register_converter("datetime", sqlite_base.decoder(parse_datetime))
Database.register_converter("timestamp", sqlite_base.decoder(parse_datetime))
Database.register_adapter(decimal.Decimal, str)
Database.register_adapter(datetime.date, sqlite_base.adapt_date)
Database.register_adapter(datetime.datetime, sqlite_base.adapt_datetime)


def sqlio_version_info():
    """sqlio's version as a tuple of ints, for get_database_version."""
    return tuple(int(part) for part in sqlio.sqlio_version.split("."))


class SQLioCursorWrapper(Database.Cursor):
    """Django's SQLiteCursorWrapper on sqlio's Cursor.

    Django's wrapper derives from the standard library's sqlite3.Cursor and
    calls super(), so it cannot be reused on sqlio's; its placeholder
    conversion can: ``convert_query`` turns ``%s`` into ``?`` and ``%%`` into
    ``%`` (``%(name)s`` into ``:name`` for a mapping) whenever parameters are
    given, and ``execute`` without parameters passes the SQL unchanged.
    """

    convert_query = sqlite_base.SQLiteCursorWrapper.convert_query

    def execute(self, query, params=None):
        if params is None:
            return super().execute(query)
        param_names = list(params) if isinstance(params, Mapping) else None
        query = self.convert_query(query, param_names=param_names)
        return super().execute(query, params)

    def executemany(self, query, param_list):
        peekable, param_list = tee(iter(param_list))
        if (params := next(peekable, None)) and isinstance(params, Mapping):
            param_names = list(params)
        else:
            param_names = None
        query = self.convert_query(query, param_names=param_names)
        return super().executemany(query, param_list)


class DatabaseWrapper(sqlite_base.DatabaseWrapper):
    # vendor stays "sqlite": Django's expressions pick their SQLite forms
    # (as_sqlite) by it, and that is the SQL sqlio follows.
    display_name = "sqlio"

    Database = Database
    SchemaEditorClass = DatabaseSchemaEditor
    client_class = DatabaseClient
    creation_class = DatabaseCreation
    features_class = DatabaseFeatures
    ops_class = DatabaseOperations

    def get_database_version(self):
        return sqlio_version_info()

    def get_new_connection(self, conn_params):
        conn = Database.connect(**conn_params)
        # Django's functions (deterministic, so autocommit retries stay
        # possible, ADR-0008; RAND is not, so an autocommit write calling it
        # is not retried) and aggregates (evaluated from M6-8b); sqlio
        # answers sqlite_compileoption_used('ENABLE_MATH_FUNCTIONS') with 0,
        # so Django registers its own math functions too.
        register_functions(conn)
        # M6-3: PRAGMA foreign_keys = ON and PRAGMA legacy_alter_table = OFF.
        for init_command in self.init_commands:
            if init_command := init_command.strip():
                conn.execute(init_command)
        return conn

    def create_cursor(self, name=None):
        return self.connection.cursor(factory=SQLioCursorWrapper)
