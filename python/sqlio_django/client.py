"""dbshell for sqlio_django: refused (ADR-0012, FR-DJ-02)."""

from django.core.exceptions import ImproperlyConfigured
from django.db.backends.base.client import BaseDatabaseClient


class DatabaseClient(BaseDatabaseClient):
    executable_name = "python -m sqlio"

    @classmethod
    def settings_to_cmd_args_env(cls, settings_dict, parameters):
        # Django's SQLite backend runs the sqlite3 program on the database
        # file: a second process, which sqlio refuses while the file is open
        # (multi-process access is M8). The sqlio shell can open a copy.
        raise ImproperlyConfigured(
            "dbshell is not available with sqlio_django: another process cannot "
            "open the database while this one has it open. Use "
            "'python -m sqlio <copy of the database file>' on a copy."
        )
