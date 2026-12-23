"""sqlio: an embedded SQL database engine with concurrent write transactions.

The Python package (roadmap M5) is a DB-API 2.0 driver meant to replace
the standard library's sqlite3 (``import sqlio as sqlite3``); its DB-API
layer comes with M5-3. M5-1 gives the package and the engine's version.
"""

from . import _sqlio

#: The engine's version, as the C ABI reports it (sqlio_libversion).
sqlio_version = _sqlio.libversion()

#: The package's version: the engine's, since both are built from one project.
__version__ = sqlio_version

__all__ = ["__version__", "sqlio_version"]
