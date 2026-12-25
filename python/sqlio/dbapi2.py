"""The DB-API 2.0 (PEP 249) layer of sqlio, after CPython's sqlite3 (roadmap M5-3).

It follows CPython 3.14's ``Modules/_sqlite`` (cursor.c, connection.c,
statement.c, row.c, util.c) so that ``import sqlio as sqlite3`` behaves the
same: the same implicit transactions (the legacy ``isolation_level`` mode and
3.12's ``autocommit``), the same statement cache, the same checks in the same
order and the same messages for the errors this layer raises itself. Errors
from the engine carry its message and extended result code.

User functions (M6-2a), adapters and converters with ``detect_types``
(M6-2b, microprotocols.c and cursor.c) are as CPython's. Not yet here:
aggregates' evaluation (M6-8b), collations, the authorizer, backup.
"""

import collections.abc
import datetime
import inspect
import operator
import os
import sys
import threading
import time
import warnings
from collections import OrderedDict

from . import _sqlio
from ._codes import _ERROR_CODES

__all__ = [
    "apilevel", "threadsafety", "paramstyle", "LEGACY_TRANSACTION_CONTROL",
    "PARSE_DECLTYPES", "PARSE_COLNAMES",
    "connect", "Connection", "Cursor", "Row",
    "Warning", "Error", "InterfaceError", "DatabaseError", "DataError",
    "OperationalError", "IntegrityError", "InternalError", "ProgrammingError",
    "NotSupportedError",
    "Date", "Time", "Timestamp", "DateFromTicks", "TimeFromTicks",
    "TimestampFromTicks", "Binary", "complete_statement", "enable_callback_tracebacks",
    "PrepareProtocol", "adapters", "converters", "adapt", "register_adapter", "register_converter",
]

apilevel = "2.0"
#: Threads may share the module, not connections (requirements FR-PY-01).
threadsafety = 1
paramstyle = "qmark"
LEGACY_TRANSACTION_CONTROL = -1
#: detect_types flags (M6-2b): a converter chosen by the declared type of
#: a result column, or by "[type]" in its name.
PARSE_DECLTYPES = 1
PARSE_COLNAMES = 2

Date = datetime.date
Time = datetime.time
Timestamp = datetime.datetime


def DateFromTicks(ticks):
    return Date(*time.localtime(ticks)[:3])


def TimeFromTicks(ticks):
    return Time(*time.localtime(ticks)[3:6])


def TimestampFromTicks(ticks):
    return Timestamp(*time.localtime(ticks)[:6])


Binary = memoryview

# The limit categories CPython exports (module.c, add_integer_constants), for
# Connection.setlimit and getlimit.
_LIMITS = {
    "SQLITE_LIMIT_LENGTH": 0, "SQLITE_LIMIT_SQL_LENGTH": 1, "SQLITE_LIMIT_COLUMN": 2,
    "SQLITE_LIMIT_EXPR_DEPTH": 3, "SQLITE_LIMIT_COMPOUND_SELECT": 4, "SQLITE_LIMIT_VDBE_OP": 5,
    "SQLITE_LIMIT_FUNCTION_ARG": 6, "SQLITE_LIMIT_ATTACHED": 7, "SQLITE_LIMIT_LIKE_PATTERN_LENGTH": 8,
    "SQLITE_LIMIT_VARIABLE_NUMBER": 9, "SQLITE_LIMIT_TRIGGER_DEPTH": 10, "SQLITE_LIMIT_WORKER_THREADS": 11,
}
globals().update(_LIMITS)
__all__ += list(_LIMITS)

# The SQLITE_* result codes, as module constants (module.c, add_error_constants).
globals().update(_ERROR_CODES)
__all__ += list(_ERROR_CODES)
_ERROR_NAMES = {}
for _name, _value in _ERROR_CODES.items():
    _ERROR_NAMES.setdefault(_value, _name)  # the first name of a value, as pysqlite_error_name
del _name, _value


# --- Exceptions (PEP 249) --------------------------------------------------------

class Warning(Exception):  # noqa: A001 - the DB-API name
    pass


class Error(Exception):
    pass


class InterfaceError(Error):
    pass


class DatabaseError(Error):
    pass


class DataError(DatabaseError):
    pass


class OperationalError(DatabaseError):
    pass


class IntegrityError(DatabaseError):
    pass


class InternalError(DatabaseError):
    pass


class ProgrammingError(DatabaseError):
    pass


class NotSupportedError(DatabaseError):
    pass


for _cls in (Warning, Error, InterfaceError, DatabaseError, DataError, OperationalError,
             IntegrityError, InternalError, ProgrammingError, NotSupportedError):
    _cls.__module__ = "sqlio"
del _cls

# The class of a result code, by its primary code (CPython's util.c,
# get_exception_class). NOMEM (7) is MemoryError, OK (0) no error.
_CLASS_OF_CODE = {
    2: InternalError, 12: InternalError,  # INTERNAL, NOTFOUND
    1: OperationalError, 3: OperationalError, 4: OperationalError, 5: OperationalError,
    6: OperationalError, 8: OperationalError, 9: OperationalError, 10: OperationalError,
    13: OperationalError, 14: OperationalError, 15: OperationalError,
    16: OperationalError, 17: OperationalError,  # ERROR, PERM, ABORT, BUSY, LOCKED,
    # READONLY, INTERRUPT, IOERR, FULL, CANTOPEN, PROTOCOL, EMPTY, SCHEMA
    11: DatabaseError,  # CORRUPT
    18: DataError,  # TOOBIG
    19: IntegrityError, 20: IntegrityError,  # CONSTRAINT, MISMATCH
    21: InterfaceError, 25: InterfaceError,  # MISUSE, RANGE
}


def _db_error(e):
    """The DB-API exception for an engine error (_sqlio.Error), with its
    extended result code and that code's name (util.c, raise_exception)."""
    code = e.sqlite_errorcode
    if code & 0xFF == 7:
        return MemoryError()
    exc = _CLASS_OF_CODE.get(code & 0xFF, DatabaseError)(str(e))
    exc.sqlite_errorcode = code
    exc.sqlite_errorname = _ERROR_NAMES.get(code, "unknown")
    return exc


class _Translate:
    """``with _translate:`` raises an engine error as its DB-API exception."""

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        if exc_type is not None and issubclass(exc_type, _sqlio.Error):
            raise _db_error(exc) from None
        return False


_translate = _Translate()


# --- SQL text --------------------------------------------------------------------

def _lstrip_sql(sql, pos=0):
    """The index of the first character that is not whitespace or a comment, or
    None (statement.c, lstrip_sql)."""
    n = len(sql)
    while pos < n:
        ch = sql[pos]
        if ch in " \t\f\n\r":
            pos += 1
        elif ch == "-" and sql.startswith("--", pos):
            end = sql.find("\n", pos + 2)
            if end < 0:
                return None
            pos = end + 1
        elif ch == "/" and sql.startswith("/*", pos):
            end = sql.find("*/", pos + 2)
            if end < 0:
                return None
            pos = end + 2
        else:
            return pos
    return None


_ASCII_LOWER = str.maketrans("ABCDEFGHIJKLMNOPQRSTUVWXYZ", "abcdefghijklmnopqrstuvwxyz")


def _is_dml(sql):
    """Whether a statement starts a transaction implicitly: INSERT, UPDATE,
    DELETE or REPLACE (statement.c; SELECT is the exception, bpo-9924)."""
    pos = _lstrip_sql(sql)
    if pos is None:
        return False
    head = sql[pos:pos + 7].translate(_ASCII_LOWER)
    return head.startswith(("insert", "update", "delete")) or head == "replace"


def _type_name(obj):
    """CPython's tp_name: qualified with its module for a built-in type."""
    t = type(obj)
    if t.__flags__ & (1 << 9) or t.__module__ == "builtins":  # Py_TPFLAGS_HEAPTYPE
        return t.__name__
    return f"{t.__module__}.{t.__name__}"


# --- Adapters and converters (M6-2b; CPython's microprotocols.c, module.c) ------------

class PrepareProtocol:
    """The protocol adapters are registered for (sqlite3.PrepareProtocol). As
    CPython's, it takes any arguments and ignores them."""

    def __init__(self, *args, **kwargs):
        pass


PrepareProtocol.__module__ = "sqlio"

#: (type, protocol) -> callable, as sqlite3.adapters.
adapters = {}
#: NAME -> callable, as sqlite3.converters (names in upper case).
converters = {}
_MISSING = object()
_HERE = (os.path.dirname(__file__),)  # sqlio's own frames, skipped by the default adapters' warnings
_base_type_adapted = False  # an adapter for int, float, str or bytearray: every value is adapted


def register_adapter(type, adapter, /):
    """Registers a callable that turns a value of `type` into one SQLite
    takes (module.c, register_adapter)."""
    global _base_type_adapted
    if type in (int, float, str, bytearray):
        _base_type_adapted = True
    adapters[(type, PrepareProtocol)] = adapter


def register_converter(typename, converter, /):
    """Registers a callable that turns the bytes of a column of that type
    into a Python object (module.c, register_converter; detect_types)."""
    if not isinstance(typename, str):
        raise TypeError(f"register_converter() argument 1 must be str, not {_type_name(typename)}")
    converters[typename.upper()] = converter


def adapt(obj, proto=PrepareProtocol, alt=_MISSING, /):
    """obj adapted for proto (microprotocols.c, pysqlite_microprotocols_adapt):
    a registered adapter for its exact type, else proto.__adapt__(obj), else
    obj.__conform__(proto) (each skipped when it returns None or raises
    TypeError), else alt, else ProgrammingError "can't adapt"."""
    adapter = adapters.get((type(obj), proto), _MISSING)
    if adapter is not _MISSING:
        return adapter(obj)
    for target, attribute, argument in ((proto, "__adapt__", obj), (obj, "__conform__", proto)):
        method = getattr(target, attribute, None)
        if method is None:
            continue
        try:
            adapted = method(argument)
        except TypeError:
            continue
        if adapted is not None:
            return adapted
    if alt is not _MISSING:
        return alt
    raise ProgrammingError("can't adapt")


def _bound_value(value):
    """A parameter as it is bound (cursor.c, bind_parameters and need_adapt):
    an exact int, float, str or bytearray as it is, unless an adapter was
    registered for one of those; anything else adapted, or as it is."""
    if not _base_type_adapted and type(value) in (int, float, str, bytearray):
        return value
    return adapt(value, PrepareProtocol, value)


def _register_adapters_and_converters():
    """The default adapters and converters (Lib/sqlite3/dbapi2.py), deprecated
    since Python 3.12, so warning there."""
    warn = sys.version_info >= (3, 12)  # with skip_file_prefixes: the warning is the caller's
    msg = ("The default {what} is deprecated as of Python 3.12; "
           "see the sqlite3 documentation for suggested replacement recipes")

    def adapt_date(val):
        if warn:
            warnings.warn(msg.format(what="date adapter"), DeprecationWarning,
                          stacklevel=2, skip_file_prefixes=_HERE)
        return val.isoformat()

    def adapt_datetime(val):
        if warn:
            warnings.warn(msg.format(what="datetime adapter"), DeprecationWarning,
                          stacklevel=2, skip_file_prefixes=_HERE)
        return val.isoformat(" ")

    def convert_date(val):
        if warn:
            warnings.warn(msg.format(what="date converter"), DeprecationWarning,
                          stacklevel=2, skip_file_prefixes=_HERE)
        return datetime.date(*map(int, val.split(b"-")))

    def convert_timestamp(val):
        if warn:
            warnings.warn(msg.format(what="timestamp converter"), DeprecationWarning,
                          stacklevel=2, skip_file_prefixes=_HERE)
        datepart, timepart = val.split(b" ")
        year, month, day = map(int, datepart.split(b"-"))
        timepart_full = timepart.split(b".")
        hours, minutes, seconds = map(int, timepart_full[0].split(b":"))
        if len(timepart_full) == 2:
            microseconds = int("{:0<6.6}".format(timepart_full[1].decode()))
        else:
            microseconds = 0
        return datetime.datetime(year, month, day, hours, minutes, seconds, microseconds)

    register_adapter(datetime.date, adapt_date)
    register_adapter(datetime.datetime, adapt_datetime)
    register_converter("date", convert_date)
    register_converter("timestamp", convert_timestamp)


_register_adapters_and_converters()
del _register_adapters_and_converters


def _converter_for(name, decltype, detect_types):
    """The converter of a result column (cursor.c, pysqlite_build_row_cast_map):
    "[type]" in its name with PARSE_COLNAMES, else its declared type up to the
    first blank or "(" with PARSE_DECLTYPES; None for none."""
    if detect_types & PARSE_COLNAMES:
        start = None
        for pos, ch in enumerate(name):
            if ch == "[":
                start = pos + 1
            elif ch == "]" and start is not None:
                converter = converters.get(name[start:pos].upper())
                if converter is not None:
                    return converter
                break
    if detect_types & PARSE_DECLTYPES and decltype is not None:
        end = len(decltype)
        for pos, ch in enumerate(decltype):
            if ch in " (":
                end = pos
                break
        return converters.get(decltype[:end].upper())
    return None


def _column_name(name, detect_types):
    """A result column's name in description (cursor.c,
    _pysqlite_build_column_name): with PARSE_COLNAMES, cut before "[" and a
    blank before it."""
    if not detect_types & PARSE_COLNAMES:
        return name
    pos = name.find("[")
    if pos < 0:
        return name
    if pos > 0 and name[pos - 1] == " ":
        pos -= 1
    return name[:pos]


class _Statement:
    """A prepared statement of a connection, cached by its SQL text."""

    __slots__ = ("native", "is_dml", "readonly", "busy", "orphaned", "names", "named")

    def __init__(self, native, is_dml):
        self.native = native  # None for a text with no statement
        self.is_dml = is_dml
        with _translate:
            self.readonly = native is None or native.readonly()
            count = 0 if native is None else native.parameter_count()
            # Each parameter's name (":a", "?3") or None, as
            # sqlite3_bind_parameter_name gives them; fixed at prepare.
            self.names = tuple(native.parameter_name(i) for i in range(1, count + 1))
        self.named = any(name is not None and name[0] != "?" for name in self.names)
        self.busy = False  # stepping or stepped to a row, and not reset since
        self.orphaned = False  # busy, but its cursor is gone: reset at next use

    def reset(self):
        """Resets it, as CPython's stmt_reset, ignoring what reset reports: only
        a refused call (the connection closed, or in use) leaves it busy."""
        if self.native is not None:
            try:
                self.native.reset()
            except _sqlio.Error:
                return  # left busy: a cursor that needs it prepares another
        self.busy = False

    def rewind(self):
        """Resets it between runs while its cursor keeps it (busy stays set);
        what reset reports after a finished run is ignored, as CPython does."""
        if self.native is not None:
            try:
                self.native.reset()
            except _sqlio.Error:
                pass

    def resolve(self, parameters):
        """The parameters' values, in order, looked up from a sequence or a
        dict (cursor.c, bind_parameters, as CPython 3.14: a sequence for named
        placeholders is an error). This runs user code (len, __getitem__,
        __missing__), so the caller holds no lock. Returns (values, error):
        CPython binds each value before it looks up the next, so an error met
        while looking up is raised after the values before it are bound."""
        needed = len(self.names)
        if type(parameters) in (tuple, list) or (
                not isinstance(parameters, dict) and _sqlio.is_sequence(parameters)):
            supplied = len(parameters)
            if supplied != needed:
                raise ProgrammingError(
                    "Incorrect number of bindings supplied. The current statement uses "
                    f"{needed}, and there are {supplied} supplied.")
            values = []
            for i in range(supplied):
                if self.named:
                    name = self.names[i]
                    if name is not None and name[0] != "?":
                        return values, ProgrammingError(
                            f"Binding {i + 1} ('{name}') is a named parameter, but you supplied a "
                            "sequence which requires nameless (qmark) placeholders.")
                try:
                    values.append(_bound_value(parameters[i]))  # an adapter is user code too
                except Exception as e:  # noqa: BLE001 - raised after the binds before it
                    return values, e
            return values, None
        if isinstance(parameters, dict):
            values = []
            for i, name in enumerate(self.names, start=1):
                if name is None:
                    return values, ProgrammingError(
                        f"Binding {i} has no name, but you supplied a dictionary "
                        "(which has only names).")
                key = name[1:]  # without its prefix
                try:
                    value = parameters[key]
                except KeyError:
                    return values, ProgrammingError(
                        f"You did not supply a value for binding parameter :{key}.")
                except Exception as e:  # noqa: BLE001
                    return values, e
                try:
                    values.append(_bound_value(value))
                except Exception as e:  # noqa: BLE001
                    return values, e
            return values, None
        raise ProgrammingError("parameters are of unsupported type")

    def bind(self, values, error):
        """Binds what resolve() gave (under the connection's lock), then
        raises the error it met, if any."""
        for i, value in enumerate(values, start=1):
            self._bind_one(i, value)
        if error is not None:
            raise error

    def _bind_one(self, index, value):
        try:
            with _translate:
                self.native.bind(index, value)
        except TypeError:
            raise ProgrammingError(
                f"Error binding parameter {index}: type '{_type_name(value)}' "
                "is not supported") from None


class _NoLock:
    """The lock of an object whose __init__ was not called."""

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def acquire(self, blocking=True):
        return True

    def release(self):
        pass


_NO_LOCK = _NoLock()


_NO_ROW = object()  # what _fetch_row gives when the cursor has no row


# --- Row -------------------------------------------------------------------------

class Row:
    """A row that is also indexed by its columns' names, ignoring ASCII case
    (row.c)."""

    __slots__ = ("_data", "_description")

    def __init__(self, cursor, data):
        if not isinstance(cursor, Cursor):
            raise TypeError(f"Row() argument 1 must be sqlio.Cursor, not {_type_name(cursor)}")
        if not isinstance(data, tuple):
            raise TypeError(f"Row() argument 2 must be tuple, not {_type_name(data)}")
        self._data = data
        self._description = cursor.description

    def __getitem__(self, key):
        if isinstance(key, int):
            try:
                return self._data[key]
            except IndexError:
                raise IndexError("tuple index out of range") from None
        if isinstance(key, str):
            if self._description is None:
                raise IndexError(f"No item with key {key!r}")
            for i, column in enumerate(self._description):
                if _equal_ignore_case(key, column[0]):
                    return self._data[i]
            raise IndexError("No item with that key")
        if isinstance(key, slice):
            return self._data[key]
        raise IndexError("Index must be int or string")

    def __len__(self):
        return len(self._data)

    def __iter__(self):
        return iter(self._data)

    def keys(self):
        if self._description is None:
            return []
        return [column[0] for column in self._description]

    def __hash__(self):
        return hash(self._description) ^ hash(self._data)

    def __eq__(self, other):
        if not isinstance(other, Row):
            return NotImplemented
        return self._description == other._description and self._data == other._data

    def __ne__(self, other):
        if not isinstance(other, Row):
            return NotImplemented
        return not self == other


Row.__module__ = "sqlio"
collections.abc.Sequence.register(Row)


def _equal_ignore_case(left, right):
    if left == right:
        return True
    if not (isinstance(left, str) and isinstance(right, str)):
        return False
    if not (left.isascii() and right.isascii()) or len(left) != len(right):
        return False
    return left.translate(_ASCII_LOWER) == right.translate(_ASCII_LOWER)


# --- Cursor ----------------------------------------------------------------------

_NO_PARAMETERS = ()


class Cursor:
    """A cursor over a connection (cursor.c)."""

    # What a Cursor is before (or without) its __init__.
    _initialized = False
    _connection = None
    _statement = None
    _description = None
    _lastrowid = None
    _rowcount = -1
    _arraysize = 0
    _closed = False
    _locked = False
    row_factory = None

    def __init__(self, connection):
        if not isinstance(connection, Connection):
            raise TypeError(
                f"Cursor() argument 1 must be sqlio.Connection, not {_type_name(connection)}")
        if self._locked:
            raise ProgrammingError("Recursive use of cursors not allowed.")
        self._connection = connection
        self._statement = None
        self._description = None
        self._casts = None  # the row's converters (detect_types), or None
        self._lastrowid = None
        self._arraysize = 1
        self._closed = False
        self._rowcount = -1
        self.row_factory = None
        connection._check_thread()
        self._initialized = True

    def _lock(self):
        return self._connection._lock if self._connection is not None else _NO_LOCK

    @property
    def connection(self):
        return self._connection

    @property
    def description(self):
        return self._description

    @property
    def rowcount(self):
        return self._rowcount

    @property
    def lastrowid(self):
        return self._lastrowid

    @property
    def arraysize(self):
        return self._arraysize

    @arraysize.setter
    def arraysize(self, value):
        self._arraysize = _uint32(value)

    # check_cursor, in its order, in two parts: what needs no lock (so that a
    # call from a wrong thread fails at once, never waiting for the owner),
    # then, under the connection's lock, the rest.
    def _check_unlocked(self):
        if not self._initialized:
            raise ProgrammingError("Base Cursor.__init__ not called.")
        if self._closed:
            raise ProgrammingError("Cannot operate on a closed cursor.")
        self._connection._check_thread()

    def _check_locked(self):
        self._connection._check_open()
        if self._locked:
            raise ProgrammingError("Recursive use of cursors not allowed.")

    def _drop_statement(self):
        """Lets go of the statement this cursor reads (under the connection's
        lock): reset, or if the engine refuses that, marked for a reset at its
        next use, so that no one takes it busy."""
        stmt, self._statement = self._statement, None
        if stmt is not None:
            stmt.reset()
            if stmt.busy:
                stmt.orphaned = True

    def execute(self, sql, parameters=_NO_PARAMETERS, /):
        if not isinstance(sql, str):
            raise TypeError(f"execute() argument 1 must be str, not {_type_name(sql)}")
        return self._execute(False, sql, parameters)

    def executemany(self, sql, seq_of_parameters, /):
        if not isinstance(sql, str):
            raise TypeError(f"executemany() argument 1 must be str, not {_type_name(sql)}")
        return self._execute(True, sql, seq_of_parameters)

    def _execute(self, multiple, sql, second):
        # cursor.c, _pysqlite_query_execute. The connection's lock is held for
        # the engine's work only, not while user code runs (the parameters'
        # iterator), as CPython holds SQLite's mutex only inside its calls.
        # The statement is reserved (busy) from the moment it is taken until
        # the end, so no other cursor takes it between those sections.
        self._check_unlocked()
        conn = self._connection
        lock = conn._lock
        flagged = False  # whether this call set _locked (and so clears it)
        try:
            with lock:
                self._check_locked()
                self._locked = flagged = True
            if multiple:
                parameters_iter = iter(second)
            else:
                parameters_iter = iter((second,))
            with lock:
                self._description = None
                self._casts = None
                self._drop_statement()  # pending rows of this cursor
                self._statement = conn._cached_statement(sql)
                if multiple and self._statement.readonly:
                    raise ProgrammingError("executemany() can only execute DML statements.")
                if self._statement.busy:  # another cursor is reading it
                    self._statement = conn._statement(sql)
                stmt = self._statement
                stmt.reset()
                stmt.busy = True  # reserved for this call
                self._rowcount = 0 if stmt.is_dml else -1
                if (conn._autocommit == LEGACY_TRANSACTION_CONTROL
                        and conn._isolation_level is not None
                        and stmt.is_dml and conn._native_autocommit()):
                    conn._exec("BEGIN " + conn._isolation_level)
            pending = False  # whether the last run stopped at a row
            for parameters in parameters_iter:
                values, error = stmt.resolve(parameters)  # user code: no lock
                with lock:
                    conn._check_open()  # another thread may have closed it meanwhile
                    stmt.bind(values, error)
                    if stmt.native is None:
                        break  # stepping no statement reports no error (sqlite3_step(NULL))
                    with _translate:
                        pending = stmt.native.step()
                        if self._description is None and stmt.native.column_count() > 0:
                            detect = conn._detect_types
                            names = stmt.native.column_names()
                            self._description = tuple(
                                (_column_name(name, detect), None, None, None, None, None, None)
                                for name in names)
                            # The converters, chosen once per execute (cursor.c,
                            # pysqlite_build_row_cast_map).
                            self._casts = None
                            if detect:
                                casts = [_converter_for(name, decltype, detect)
                                         for name, decltype in zip(names, stmt.native.column_decltypes())]
                                if any(c is not None for c in casts):
                                    self._casts = casts
                    if not pending:
                        if stmt.is_dml:
                            self._rowcount += conn._changes()
                        stmt.rewind()
            else:
                if not multiple:
                    with lock:
                        self._lastrowid = conn._last_insert_rowid()
            with lock:
                if not pending:  # finished (or never run): no rows to read
                    stmt.busy = False
                    if self._statement is stmt:
                        self._statement = None
        except BaseException:
            if flagged:
                with lock:
                    self._drop_statement()
                    self._rowcount = -1
            raise
        finally:
            if flagged:
                self._locked = False
        return self

    def executescript(self, sql_script, /):
        # cursor.c, pysqlite_cursor_executescript_impl.
        if not isinstance(sql_script, str):
            raise TypeError(f"executescript() argument must be str, not {_type_name(sql_script)}")
        sql_script.encode("utf-8")  # as the str converter: an unencodable text fails first
        if "\0" in sql_script:
            raise ValueError("embedded null character")
        self._check_unlocked()
        conn = self._connection
        with conn._lock:
            self._check_locked()
            conn._check_length(sql_script)
            if conn._autocommit == LEGACY_TRANSACTION_CONTROL and not conn._native_autocommit():
                conn._exec("COMMIT")
            with _translate:
                conn._engine().executescript(sql_script)
        return self

    def _fetch_row(self):
        """The current row as text_factory and row_factory make it, after which
        the statement steps on (cursor.c, pysqlite_cursor_iternext); _NO_ROW
        when there is none. The factories run outside the connection's lock;
        the recursion flag covers the row's reading and the step, as CPython's
        does, so another thread sharing the cursor cannot read the same row."""
        self._check_unlocked()
        conn = self._connection
        flagged = False
        try:
            with conn._lock:
                self._check_locked()
                stmt = self._statement
                if stmt is None:
                    return _NO_ROW
                self._locked = flagged = True
                casts = self._casts
                if casts is None:
                    parts = conn._row_parts(stmt.native)
                else:
                    parts = conn._converted_row_parts(stmt.native, casts)
            # text_factory and the converters are user code: no lock.
            row = conn._apply_text_factory(*parts) if casts is None else conn._apply_converters(*parts)
            with conn._lock:
                conn._check_open()  # another thread may have closed it meanwhile
                if self._statement is stmt:  # not dropped meanwhile
                    try:
                        with _translate:
                            has_row = stmt.native.step()
                    except BaseException:
                        self._drop_statement()
                        raise
                    if not has_row:
                        if stmt.is_dml:
                            self._rowcount = conn._changes()
                        self._drop_statement()
        finally:
            if flagged:
                self._locked = False
        if self.row_factory is not None:
            row = self.row_factory(self, row)
        return row

    def __iter__(self):
        return self

    def __next__(self):
        row = self._fetch_row()
        if row is _NO_ROW:
            raise StopIteration
        return row

    def fetchone(self):
        row = self._fetch_row()
        return None if row is _NO_ROW else row

    def fetchmany(self, size=_NO_PARAMETERS):
        maxrows = self._arraysize if size is _NO_PARAMETERS else _uint32(size)
        rows = []
        while maxrows > 0:
            row = self._fetch_row()
            if row is _NO_ROW:
                break
            rows.append(row)
            maxrows -= 1
        return rows

    def fetchall(self):
        rows = []
        while True:
            row = self._fetch_row()
            if row is _NO_ROW:
                break
            rows.append(row)
        return rows

    def setinputsizes(self, sizes, /):
        pass

    def setoutputsize(self, size, column=None, /):
        pass

    def close(self):
        # cursor.c, pysqlite_cursor_close_impl, in its order.
        if self._locked:
            raise ProgrammingError("Recursive use of cursors not allowed.")
        if self._connection is None:
            raise ProgrammingError("Base Cursor.__init__ not called.")
        self._connection._check_thread()
        with self._connection._lock:
            self._connection._check_open()
            self._drop_statement()
            self._closed = True

    def __del__(self):
        # As cursor_dealloc: a statement left mid-read is reset, so its
        # connection's cached statement is free again. Never waits for the
        # connection: if another thread is inside it, the statement is only
        # marked for a reset at its next use.
        if self._statement is None:
            return
        lock = self._lock()
        if lock.acquire(blocking=False):
            try:
                self._drop_statement()
            finally:
                lock.release()
        else:
            stmt, self._statement = self._statement, None
            stmt.orphaned = True


Cursor.__module__ = "sqlio"


def _c_int(value):
    """Argument Clinic's int converter: an int that fits a C int."""
    value = operator.index(value)
    if not -0x80000000 <= value <= 0x7FFFFFFF:
        raise OverflowError("Python int too large to convert to C int")
    return value


def enable_callback_tracebacks(enable, /):
    """Print the tracebacks of exceptions raised in functions registered
    with create_function, rather than drop them (module.c; an int, as
    CPython's converter takes)."""
    if not isinstance(enable, int):
        raise TypeError(f"'{_type_name(enable)}' object cannot be interpreted as an integer")
    _sqlio.enable_callback_tracebacks(bool(enable))


def complete_statement(statement):
    """Whether the text ends with a complete SQL statement (a semicolon
    outside strings and comments), as sqlite3.complete_statement."""
    if not isinstance(statement, str):
        raise TypeError(f"complete_statement() argument 'statement' must be str, not {_type_name(statement)}")
    statement.encode("utf-8")  # as the str converter: an unencodable text fails first
    if "\0" in statement:
        raise ValueError("embedded null character")
    return _sqlio.complete(statement)


def _uint32(value):
    value = operator.index(value)
    if value < 0:
        raise ValueError("value must be positive")
    if value > 0xFFFFFFFF:
        raise OverflowError("Python int too large to convert to C uint32_t")
    return value


# --- Connection ------------------------------------------------------------------

_ISOLATION_LEVELS = ("", "DEFERRED", "IMMEDIATE", "EXCLUSIVE")


def _isolation_level(value):
    if value is None:
        return None
    if not isinstance(value, str):
        raise TypeError("isolation_level must be str or None")
    if "\0" in value:
        raise ValueError("embedded null character")
    for level in _ISOLATION_LEVELS:
        if value.translate(_ASCII_LOWER) == level.lower():
            return level
    raise ValueError("isolation_level string must be '', 'DEFERRED', 'IMMEDIATE', or 'EXCLUSIVE'")


def _autocommit(value):
    if value is True or value is False:
        return value
    if isinstance(value, int) and value == LEGACY_TRANSACTION_CONTROL:
        return LEGACY_TRANSACTION_CONTROL
    raise ValueError("autocommit must be True, False, or sqlite3.LEGACY_TRANSACTION_CONTROL")


class Connection:
    """A connection to a database (connection.c)."""

    Warning = Warning
    Error = Error
    InterfaceError = InterfaceError
    DatabaseError = DatabaseError
    DataError = DataError
    OperationalError = OperationalError
    IntegrityError = IntegrityError
    InternalError = InternalError
    ProgrammingError = ProgrammingError
    NotSupportedError = NotSupportedError

    # What a Connection is before (or without) its __init__.
    _initialized = False
    _native = None
    _check_same_thread = False
    _lock = _NO_LOCK
    _cache = None

    def __init__(self, *args, **kwargs):
        if 1 < len(args) <= 8:  # as CPython 3.14's Connection.__init__
            # Pointing at the caller's frame: connect()'s, through connect().
            via_connect = sys._getframe(1).f_code is connect.__code__
            warnings.warn(
                "Passing more than 1 positional argument to _sqlite3.Connection() is deprecated. "
                + _KEYWORD_ONLY_SOON, DeprecationWarning, stacklevel=3 if via_connect else 2)
        try:
            self._init(*args, **kwargs)
        except TypeError as e:
            if e.__traceback__.tb_next is None:  # the arguments did not bind
                message = str(e).replace("Connection._init()", "Connection()")
                raise TypeError(message.replace("_init()", "Connection()")) from None
            raise

    def _init(self, database, timeout=5.0, detect_types=0, isolation_level="",
              check_same_thread=True, factory=None, cached_statements=128, uri=False,
              *, autocommit=LEGACY_TRANSACTION_CONTROL):
        if not hasattr(type(timeout), "__float__") and not hasattr(type(timeout), "__index__"):
            raise TypeError(f"must be real number, not {_type_name(timeout)}")
        timeout_ms = int(float(timeout) * 1000)
        detect_types = _c_int(detect_types)
        path = os.fsdecode(os.fspath(database)) if not isinstance(database, str) else database
        level = _isolation_level(isolation_level)
        mode = _autocommit(autocommit)
        if self._lock is _NO_LOCK:
            self._lock = threading.RLock()
        with self._lock:  # another thread never sees it half made
            if self._native is not None:  # __init__ called again
                self._initialized = False
                self._drop_cache()
                self._close_native()
            flags = _sqlio.OPEN_READWRITE | _sqlio.OPEN_CREATE | (_sqlio.OPEN_URI if uri else 0)
            with _translate:
                native = _sqlio.connect(path, flags, timeout_ms)
            self._native = native
            self._isolation_level = level
            self._detect_types = detect_types
            self._autocommit = mode
            self._check_same_thread = bool(check_same_thread)
            self._thread_ident = threading.get_ident()
            self._cache_size = max(int(cached_statements), 0)
            self._cache = OrderedDict()
            self.row_factory = None
            self.text_factory = str
            self._initialized = True
            if mode is False:
                self._exec("BEGIN")

    # --- checks (connection.c) ---------------------------------------------------

    def _check_thread(self):
        if self._check_same_thread and threading.get_ident() != self._thread_ident:
            raise ProgrammingError(
                "SQLite objects created in a thread can only be used in that same thread. "
                f"The object was created in thread id {self._thread_ident} and this is "
                f"thread id {threading.get_ident()}.")

    def _engine(self):
        """The engine connection; ProgrammingError once closed, also by another
        thread between two of a call's sections (each under the lock)."""
        native = self._native
        if native is None:
            self._check_open()
        return native

    def _check_open(self):
        if not self._initialized:
            raise ProgrammingError("Base Connection.__init__ not called.")
        if self._native is None:
            raise ProgrammingError("Cannot operate on a closed database.")

    # --- engine helpers ------------------------------------------------------------

    def _exec(self, sql):
        """Runs one statement to its end (connection_exec_stmt)."""
        with _translate:
            stmt, _ = self._engine().prepare(sql)
            if stmt is not None:
                try:
                    while stmt.step():
                        pass
                finally:
                    stmt.finalize()

    def _native_autocommit(self):
        with _translate:
            return self._engine().autocommit()

    def _changes(self):
        with _translate:
            return self._engine().changes()

    def _last_insert_rowid(self):
        with _translate:
            return self._engine().last_insert_rowid()

    def _check_length(self, sql, size=None):
        """DataError past SQLITE_LIMIT_SQL_LENGTH; `size`: the text's UTF-8 bytes."""
        with _translate:
            limit = self._engine().limit(_sqlio.LIMIT_SQL_LENGTH, -1)
        if len(sql) > limit // 4 and (size if size is not None else len(sql.encode("utf-8"))) > limit:
            raise DataError("query string is too large")

    def _statement(self, sql):
        """A new statement (statement.c, pysqlite_statement_create, in its
        order: the text encoded, its length, a NUL, then prepare)."""
        size = len(sql.encode("utf-8"))  # UnicodeEncodeError first, as PyUnicode_AsUTF8AndSize
        self._check_length(sql, size)
        if "\0" in sql:
            raise ProgrammingError("the query contains a null character")
        with _translate:
            native, tail = self._engine().prepare(sql)
            if _lstrip_sql(tail) is not None:
                if native is not None:
                    native.finalize()
                raise ProgrammingError("You can only execute one statement at a time.")
        return _Statement(native, _is_dml(sql))

    def _cached_statement(self, sql):
        """The statement for a text from the LRU cache of cached_statements."""
        stmt = self._cache.get(sql)
        if stmt is not None:
            self._cache.move_to_end(sql)
            if stmt.orphaned:  # dropped mid-read where it could not be reset
                stmt.reset()
                stmt.orphaned = stmt.busy
            return stmt
        stmt = self._statement(sql)
        if self._cache_size > 0:
            self._cache[sql] = stmt
            if len(self._cache) > self._cache_size:
                self._cache.popitem(last=False)
        return stmt

    def _row_parts(self, native):
        """What the current row is made of, read under the lock: (row, None,
        None) when it is final, else (raw row, column types, factory) for
        _apply_text_factory (cursor.c, _pysqlite_fetch_one_row)."""
        factory = self.text_factory
        with _translate:
            if factory is str:
                try:
                    return native.row(), None, None
                except UnicodeDecodeError:
                    pass
                types = native.column_types()
                raw = native.row(True)
                names = native.column_names()
                for i, kind in enumerate(types):
                    if kind == _sqlio.TEXT:
                        try:
                            raw[i].decode("utf-8")
                        except UnicodeDecodeError:
                            raise OperationalError(_decode_message(names[i], raw[i])) from None
                raise OperationalError("Could not decode to UTF-8")
            return native.row(True), native.column_types(), factory

    def _converted_row_parts(self, native, casts):
        """What a row with converters is made of, read under the lock: each
        converted column's bytes (a number as its text, None for NULL), the
        others as _row_parts reads them (cursor.c, _pysqlite_fetch_one_row)."""
        with _translate:
            raw = native.row(True)
            types = native.column_types()
            names = native.column_names()
            values = {i: native.column_bytes(i) for i, c in enumerate(casts) if c is not None}
        return raw, types, names, self.text_factory, casts, values

    @staticmethod
    def _apply_converters(raw, types, names, factory, casts, values):
        """The row with its converted columns converted and its other TEXT
        made by text_factory, column by column (user code: no lock)."""
        row = []
        for i, (v, kind) in enumerate(zip(raw, types)):
            converter = casts[i]
            if converter is not None:
                b = values[i]
                row.append(None if b is None else converter(b))
                continue
            if kind == _sqlio.TEXT:
                if factory is str:
                    try:
                        v = v.decode("utf-8")
                    except UnicodeDecodeError:
                        raise OperationalError(_decode_message(names[i], v)) from None
                elif factory is bytearray:
                    v = bytearray(v)
                elif factory is not bytes:
                    v = factory(v)
            row.append(v)
        return tuple(row)

    @staticmethod
    def _apply_text_factory(raw, types, factory):
        """The row with its TEXT made by text_factory (user code: no lock)."""
        if types is None or _sqlio.TEXT not in types or factory is bytes:
            return raw
        if factory is bytearray:
            return tuple(bytearray(v) if kind == _sqlio.TEXT else v for v, kind in zip(raw, types))
        return tuple(factory(v) if kind == _sqlio.TEXT else v for v, kind in zip(raw, types))

    # --- the DB-API ----------------------------------------------------------------

    def cursor(self, factory=Cursor):
        self._check_thread()
        self._check_open()
        cursor = factory(self)
        if not isinstance(cursor, Cursor):
            raise TypeError(f"factory must return a cursor, not {_type_name(cursor)}")
        if self.row_factory is not None:
            cursor.row_factory = self.row_factory
        return cursor

    # As connection.c: the argument converted first, then a plain Cursor
    # (Connection.cursor itself, not an override of it).
    def execute(self, sql, parameters=_NO_PARAMETERS, /):
        if not isinstance(sql, str):
            raise TypeError(f"execute() argument 1 must be str, not {_type_name(sql)}")
        return Connection.cursor(self).execute(sql, parameters)

    def executemany(self, sql, parameters, /):
        if not isinstance(sql, str):
            raise TypeError(f"executemany() argument 1 must be str, not {_type_name(sql)}")
        return Connection.cursor(self).executemany(sql, parameters)

    def executescript(self, sql_script, /):
        return Connection.cursor(self).executescript(sql_script)

    # The thread is checked before the lock is taken: a wrong thread fails at
    # once instead of waiting for the owner.
    def commit(self):
        self._check_thread()
        with self._lock:
            self._check_open()
            if self._autocommit == LEGACY_TRANSACTION_CONTROL:
                if not self._native_autocommit():
                    self._exec("COMMIT")
            elif self._autocommit is False:
                self._exec("COMMIT")
                self._exec("BEGIN")

    def rollback(self):
        self._check_thread()
        with self._lock:
            self._check_open()
            if self._autocommit == LEGACY_TRANSACTION_CONTROL:
                if not self._native_autocommit():
                    self._exec("ROLLBACK")
            elif self._autocommit is False:
                self._exec("ROLLBACK")
                self._exec("BEGIN")

    def close(self):
        self._check_thread()
        if not self._initialized:
            raise ProgrammingError("Base Connection.__init__ not called.")
        with self._lock:
            self._drop_cache()
            self._close_native()

    def _drop_cache(self):
        cache, self._cache = self._cache, OrderedDict()
        for stmt in (cache or {}).values():
            if not stmt.busy and stmt.native is not None:
                try:
                    stmt.native.finalize()  # one a cursor reads goes with the cursor
                except _sqlio.Error:
                    pass  # refused: it is finalized when dropped

    def _close_native(self):
        """connection.c, connection_close: a transaction of autocommit=False is
        rolled back; the engine closes once its statements are finalized."""
        native = self._native
        if native is None:
            return
        try:
            if self._autocommit is False and not self._native_autocommit():
                self._exec("ROLLBACK")
        finally:
            self._native = None
            try:
                native.close()
            except _sqlio.Error:
                pass  # in use by another thread: closes with its last reference

    def setlimit(self, category, limit, /):
        """Sets a run-time limit; returns its previous value (connection.c,
        setlimit_impl). A negative limit only reads it."""
        category, limit = _c_int(category), _c_int(limit)
        self._check_thread()
        with self._lock:
            self._check_open()
            with _translate:
                old = self._engine().limit(category, limit)
        if old < 0:
            raise ProgrammingError("'category' is out of bounds")
        return old

    def getlimit(self, category, /):
        """A run-time limit's value (connection.c, getlimit_impl)."""
        return self.setlimit(category, -1)

    def create_function(self, name, narg, func, *, deterministic=False):
        """Registers func as an SQL function of narg arguments (-1: any)
        (connection.c, create_function_impl). As in CPython, func None is
        registered as it is: the function then fails when called (it is not
        removed). A deterministic function counts as constant
        and does not stop an autocommit statement from being retried after
        a conflict. OperationalError "Error creating function" when the
        engine refuses (an argument count out of range, a function replaced
        while a statement of the connection runs)."""
        if not isinstance(name, str):
            raise TypeError(f"create_function() argument 'name' must be str, not {_type_name(name)}")
        narg = _c_int(narg)
        self._check_thread()
        with self._lock:
            self._check_open()
            self._check_arguments(narg, "narg")
            with _translate:
                rc = self._engine().create_function(name, narg, func, bool(deterministic))
        if rc != 0:  # SQLITE_OK
            raise OperationalError("Error creating function")

    def create_aggregate(self, name, n_arg, aggregate_class):
        """Registers an aggregate (connection.c, create_aggregate_impl) with
        the engine, which evaluates aggregates from M6-8b: until then a
        query calling it fails with "aggregate functions are not supported",
        while it already hides a function of that name and count, as in
        SQLite."""
        if not isinstance(name, str):
            raise TypeError(f"create_aggregate() argument 'name' must be str, not {_type_name(name)}")
        n_arg = _c_int(n_arg)
        self._check_thread()
        with self._lock:
            self._check_open()
            self._check_arguments(n_arg, "n_arg")
            with _translate:
                rc = self._engine().create_aggregate(name, n_arg, aggregate_class)
        if rc != 0:  # SQLITE_OK
            raise OperationalError("Error creating aggregate")

    def _check_arguments(self, n, parameter):
        # CPython 3.14 checks an argument count against the connection's
        # SQLITE_LIMIT_FUNCTION_ARG first (check_num_params); before 3.14
        # SQLite decides (-1 to 1000: "Error creating function").
        if sys.version_info >= (3, 14):
            with _translate:
                limit = self._engine().limit(SQLITE_LIMIT_FUNCTION_ARG, -1)
            if not -1 <= n <= limit:
                raise ProgrammingError(f"'{parameter}' must be between -1 and {limit}, not {n}")

    def interrupt(self):
        # No lock: it must reach a statement running in another thread.
        native = self._native  # read once: a close may clear it meanwhile
        if native is None:
            self._check_open()
        try:
            native.interrupt()
        except _sqlio.Error as e:
            if self._native is None:  # closed by another thread meanwhile
                self._check_open()
            raise _db_error(e) from None

    @property
    def in_transaction(self):
        with self._lock:
            self._check_open()
            return not self._native_autocommit()

    @property
    def total_changes(self):
        with self._lock:
            self._check_open()
            with _translate:
                return self._engine().total_changes()

    @property
    def isolation_level(self):
        self._check_open()
        return self._isolation_level

    @isolation_level.setter
    def isolation_level(self, value):
        if value is None:
            self._isolation_level = None
            self.commit()  # re-enables autocommit
            return
        self._isolation_level = _isolation_level(value)

    @isolation_level.deleter
    def isolation_level(self):
        raise AttributeError("cannot delete attribute")

    @property
    def autocommit(self):
        self._check_thread()
        self._check_open()
        return self._autocommit

    @autocommit.setter
    def autocommit(self, value):
        self._check_thread()
        with self._lock:
            self._check_open()
            self._autocommit = _autocommit(value)
            if self._autocommit is True:
                if not self._native_autocommit():
                    self._exec("COMMIT")
            elif self._autocommit is False:
                if self._native_autocommit():
                    self._exec("BEGIN")

    @autocommit.deleter
    def autocommit(self):
        raise AttributeError("cannot delete autocommit attribute")

    def __enter__(self):
        self._check_open()
        return self

    def __exit__(self, exc_type, exc_value, exc_tb):
        if exc_type is None and exc_value is None and exc_tb is None:
            try:
                self.commit()
            except BaseException as commit_error:
                # Commit failed: roll back to release the database; if that
                # fails too, the rollback's error carries the commit's.
                try:
                    self.rollback()
                except BaseException:
                    raise  # its __context__ is the commit's error
                raise commit_error
        else:
            self.rollback()
        return False

    def __del__(self):
        if self._native is None:
            return
        warnings.warn(f"unclosed database in {self!r}", ResourceWarning, source=self)
        try:
            self._close_native()
        except Exception:
            pass  # nothing to report it to from a finalizer


Connection.__module__ = "sqlio"
Connection.__init__.__signature__ = inspect.signature(Connection._init)


def _decode_message(name, raw):
    """cursor.c's message for TEXT that is not UTF-8, cut to its 200-byte
    buffer and decoded as ASCII with replacements."""
    text = raw.split(b"\0", 1)[0]
    message = b"Could not decode to UTF-8 column '" + name.encode("utf-8") + b"' with text '" + text + b"'"
    return message[:198].decode("ascii", "replace")


_KEYWORD_ONLY_SOON = (
    "Parameters 'timeout', 'detect_types', 'isolation_level', 'check_same_thread', "
    "'factory', 'cached_statements' and 'uri' will become keyword-only parameters "
    "in Python 3.15.")


def connect(*args, **kwargs):
    """connect(database, timeout=5.0, detect_types=0, isolation_level='',
    check_same_thread=True, factory=Connection, cached_statements=128,
    uri=False, *, autocommit=LEGACY_TRANSACTION_CONTROL)

    Opens a connection to the database file ``database`` (":memory:" for one
    in memory), as sqlite3.connect: the arguments go to ``factory`` as given
    (module.c, pysqlite_connect)."""
    if 1 < len(args) <= 8:
        warnings.warn(
            "Passing more than 1 positional argument to sqlite3.connect() is deprecated. "
            + _KEYWORD_ONLY_SOON, DeprecationWarning, stacklevel=2)
    factory = args[5] if len(args) > 5 else kwargs.get("factory", Connection)
    return factory(*args, **kwargs)
