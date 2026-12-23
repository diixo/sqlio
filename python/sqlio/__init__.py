"""sqlio: an embedded SQL database engine with concurrent write transactions.

The Python package (roadmap M5) is a DB-API 2.0 driver meant to replace
the standard library's sqlite3 (``import sqlio as sqlite3``): the DB-API
layer is ``sqlio.dbapi2`` (M5-3), over the native module ``sqlio._sqlio``.
"""

from . import _sqlio
from .dbapi2 import *  # noqa: F401,F403 - the DB-API is the package's API
from .dbapi2 import __all__ as _dbapi2_all

#: The engine's version, as the C ABI reports it (sqlio_libversion).
sqlio_version = _sqlio.libversion()

#: The package's version: the engine's, since both are built from one project.
__version__ = sqlio_version

__all__ = ["__version__", "sqlio_version", *_dbapi2_all]
