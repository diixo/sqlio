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
- ``dbshell`` (``client``) and the test databases (``creation``: no
  cloning; one test process).

Reused unchanged from Django's SQLite backend: the introspection, the rest
of the operations, and the schema editor, whose ``quote_value`` still uses
the standard library's ``sqlite3.adapt`` until sqlio's adapters come (M6-2).

Status (M6-2a): it connects, registers Django's functions, and runs what
the engine supports; converters and adapters come in M6-2b, the PRAGMAs in
M6-3, and the SQL Django's migrations need in M6-4 onward.
"""
