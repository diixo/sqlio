"""sqlio_django: a Django backend for sqlio (roadmap M6, ADR-0012).

Set ``"ENGINE": "sqlio_django"`` in ``settings.DATABASES``. The backend is a
subclass of Django 5.2's SQLite backend (``django.db.backends.sqlite3``):
the SQL it emits is the SQL Django emits for SQLite, which sqlio aims to run.
What is tied to the standard library's ``sqlite3`` is replaced (ADR-0012):

- the driver module and the connection (``base``),
- the cursor wrapper (``base.SQLioCursorWrapper``, reusing Django's
  placeholder conversion),
- the feature flags, set by what sqlio supports rather than by an SQLite
  version (``features``), and ``force_group_by`` (``operations``),
- the converters and adapters Django registers on ``sqlite3``,
  registered on ``sqlio`` (``base``), and ``quote_value`` with ``sqlio.adapt``
  (``schema``),
- ``dbshell`` (``client``) and the test databases (``creation``: no
  cloning; one test process).

Reused unchanged from Django's SQLite backend: the introspection, the rest
of the operations and of the schema editor.

Status (M6-2c): it connects with Django's detect_types, registers Django's
functions, converters and adapters, opens Django's default test database (a
named shared in-memory one), and runs what the engine supports; the PRAGMAs
come in M6-3, and the SQL Django's migrations need in M6-4 onward.
"""
