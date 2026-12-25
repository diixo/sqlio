// The native module sqlio._sqlio (roadmap M5-2; ADR-0004, spec §8.2): CPython's
// limited API (3.11) over the engine's public C ABI only (include/sqlio/sqlio.h).
//
// It gives the DB-API layer (python/sqlio, M5-3) two types:
// - Connection, from connect(): close, interrupt, prepare, and the
//   connection's state (changes, last rowid, transaction state, limits);
// - Statement, from Connection.prepare(): bind, step, row, columns, reset,
//   finalize.
//
// Rules (FR-PY-02):
// - Arguments are converted and pinned before the GIL is released: a bound
//   str or buffer is held by the statement until it is bound again, the
//   bindings are cleared or the statement is finalized, so the engine reads
//   it in place (SQLIO_STATIC) with no copy.
// - The GIL is released around every engine call that may wait or run long
//   (open, prepare, step, reset, finalize, close) and taken again before any
//   Python object is touched or any exception made.
// - The C ABI lets one thread at a time into a connection. Each connection
//   has a lock that every call here takes without waiting (try_lock): a call
//   that finds another thread inside the connection raises at once instead
//   of entering it, so an object is never freed or reused under a thread
//   that is still inside it. A call made from Python code that runs while
//   the same thread is inside (a __del__, a buffer's release) is refused too,
//   before try_lock. interrupt() takes no lock (any thread may).
// - Nothing here waits for a connection's lock. A statement dropped while its
//   connection is in use (by another thread, or further up this thread's
//   stack) is queued on the connection, and whoever leaves the connection
//   next finalizes it and lets its pinned values go.
// - A statement holds a strong reference to its connection, so the
//   connection object outlives its statements; Connection.close() closes the
//   engine connection once its last statement is finalized (close_v2), and
//   after it a statement refuses everything but finalize.
// - Errors are raised as Error with the message and the extended result code
//   (sqlite_errorcode); the DB-API layer maps them to its classes (M5-4).
//
// One module per process: the types and the exception live in globals, and
// a second initialization (a reload, a re-import after removing it from
// sys.modules, another interpreter) is refused rather than replacing them.

// Python.h first, as CPython asks (it may set feature macros).
#include <Python.h>

#include "sqlio/sqlio.h"

#if defined(SQLIO_TEST_POINTS) && SQLIO_TEST_POINTS
#include "core/test_points.h"  // test builds only (see test_fail_syncs)
#endif

#include <climits>
#include <cstddef>
#include <atomic>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <mutex>
#include <new>
#include <string>
#include <vector>

namespace {

PyObject* g_error = nullptr;           // _sqlio.Error
PyTypeObject* g_connection = nullptr;  // _sqlio.Connection
PyTypeObject* g_statement = nullptr;   // _sqlio.Statement

constexpr int kTooBig = 18;  // SQLITE_TOOBIG
constexpr int kMisuse = 21;  // SQLITE_MISUSE
constexpr int kRange = 25;   // SQLITE_RANGE

// --- Errors -------------------------------------------------------------------

// Raises Error(message) with sqlite_errorcode = code (an extended code).
PyObject* raise_error(const char* message, int code) {
  PyObject* exc = PyObject_CallFunction(g_error, "s", message);
  if (exc == nullptr) return nullptr;
  PyObject* value = PyLong_FromLong(code);
  if (value == nullptr || PyObject_SetAttrString(exc, "sqlite_errorcode", value) < 0) {
    Py_XDECREF(value);
    Py_DECREF(exc);
    return nullptr;
  }
  Py_DECREF(value);
  PyErr_SetObject(g_error, exc);
  Py_DECREF(exc);
  return nullptr;
}

// Raises the connection's last error (read before any other call on it).
PyObject* raise_from(sqlio_db* db, int rc) {
  if (db == nullptr) return raise_error(sqlio_errstr(rc), rc);
  return raise_error(sqlio_errmsg(db), sqlio_extended_errcode(db));
}

PyObject* raise_busy() { return raise_error("the connection is in use by another thread", kMisuse); }

PyObject* raise_closed() { return raise_error("cannot operate on a closed database", kMisuse); }

PyObject* raise_recursive() {
  return raise_error("recursive use of the connection (from code run inside one of its calls)", kMisuse);
}

PyObject* raise_finalized() { return raise_error("cannot operate on a finalized statement", kMisuse); }

// --- Pinned values ----------------------------------------------------------------

// What a parameter's bound value pins: a str (its UTF-8 is read in place) or
// a buffer view.
struct Held {
  PyObject* object = nullptr;  // a str (a strong reference), or the buffer's exporter
  Py_buffer view{};
  bool is_buffer = false;
};

void release(Held& h) {
  if (h.is_buffer) {
    PyBuffer_Release(&h.view);  // drops the view's reference to its exporter
  } else {
    Py_XDECREF(h.object);
  }
  h = Held{};
}

// A statement dropped while its connection was in use, to finalize later.
struct Pending {
  sqlio_stmt* stmt;
  std::vector<Held>* held;
};

// --- Connection -----------------------------------------------------------------

struct ConnectionObject {
  PyObject_HEAD
  sqlio_db* db;            // nullptr once closed; changed under both locks
  std::mutex* lock;        // taken with try_lock by every call that enters the connection
  std::mutex* close_lock;  // close() against interrupt(), which takes no `lock`
  std::atomic<unsigned long>* owner;  // the thread holding `lock`, 0 if none
  std::vector<Pending>* pending;      // dropped statements; touched only with the GIL
};

// Finalizes the queued statements and lets their values go; the caller holds
// the GIL and the connection's lock, or the connection's last reference.
// Releasing a value may run Python code that queues more: they are taken too.
// keep_gil: finalize without releasing the GIL (see statement_dealloc).
void drain(ConnectionObject* c, bool keep_gil = false) {
  if (c->pending == nullptr || c->pending->empty()) return;
  PyObject* type = nullptr;
  PyObject* value = nullptr;
  PyObject* traceback = nullptr;
  PyErr_Fetch(&type, &value, &traceback);  // a raised error survives the releases
  while (!c->pending->empty()) {
    const Pending p = c->pending->back();
    c->pending->pop_back();
    if (p.stmt != nullptr) {
      if (keep_gil) {
        sqlio_finalize(p.stmt);
      } else {
        Py_BEGIN_ALLOW_THREADS
        sqlio_finalize(p.stmt);
        Py_END_ALLOW_THREADS
      }
    }
    if (p.held != nullptr) {
      for (Held& h : *p.held) release(h);
      delete p.held;
    }
  }
  PyErr_Restore(type, value, traceback);
}

// Holds a connection's lock for one call, if it was free; the GIL is held
// when it is made and when it ends. On leaving, it finalizes the statements
// queued meanwhile.
class Enter {
 public:
  // keep_gil: what it finalizes on leaving is finalized without releasing
  // the GIL (see statement_dealloc).
  explicit Enter(ConnectionObject* c, bool keep_gil = false) : c_(c), keep_gil_(keep_gil) {
    const unsigned long me = PyThread_get_thread_ident();
    if (c->owner->load() == me) {
      state_ = State::kRecursive;  // try_lock by the holder would be undefined
    } else if (c->lock->try_lock()) {
      c->owner->store(me);
      state_ = State::kHeld;
    } else {
      state_ = State::kBusy;
    }
  }
  ~Enter() {
    if (state_ != State::kHeld) return;
    drain(c_, keep_gil_);
    c_->owner->store(0);
    c_->lock->unlock();
  }
  Enter(const Enter&) = delete;
  Enter& operator=(const Enter&) = delete;
  explicit operator bool() const { return state_ == State::kHeld; }
  // Raises why the call may not enter.
  PyObject* refuse() const { return state_ == State::kRecursive ? raise_recursive() : raise_busy(); }

 private:
  enum class State { kHeld, kBusy, kRecursive };
  ConnectionObject* c_;
  bool keep_gil_;
  State state_ = State::kBusy;
};

ConnectionObject* as_connection(PyObject* self) { return reinterpret_cast<ConnectionObject*>(self); }

void free_object(PyObject* self) {
  PyTypeObject* type = Py_TYPE(self);
  auto free_slot = reinterpret_cast<freefunc>(PyType_GetSlot(type, Py_tp_free));
  free_slot(self);
  Py_DECREF(type);  // heap types: each instance holds one reference to its type
}

void connection_dealloc(PyObject* self) {
  ConnectionObject* c = as_connection(self);
  // No other reference exists (statements hold one), so no thread is inside it.
  drain(c);  // before the close, which waits for every statement's finalize
  if (c->db != nullptr) {
    sqlio_db* db = c->db;
    c->db = nullptr;
    Py_BEGIN_ALLOW_THREADS
    sqlio_close_v2(db);
    Py_END_ALLOW_THREADS
  }
  delete c->lock;
  c->lock = nullptr;
  delete c->close_lock;
  c->close_lock = nullptr;
  delete c->owner;
  c->owner = nullptr;
  delete c->pending;
  c->pending = nullptr;
  free_object(self);
}

// connect(path: str, flags: int, timeout_ms: int) -> Connection
PyObject* connect(PyObject* /*module*/, PyObject* args) {
  const char* path = nullptr;
  int flags = 0;
  int timeout_ms = 0;
  if (!PyArg_ParseTuple(args, "sii:connect", &path, &flags, &timeout_ms)) return nullptr;
  std::string file;
  try {
    file = path;  // pinned before the GIL goes
  } catch (const std::bad_alloc&) {
    return PyErr_NoMemory();
  }
  auto* c = reinterpret_cast<ConnectionObject*>(PyType_GenericAlloc(g_connection, 0));
  if (c == nullptr) return nullptr;
  c->db = nullptr;
  c->lock = new (std::nothrow) std::mutex();
  c->close_lock = new (std::nothrow) std::mutex();
  c->owner = new (std::nothrow) std::atomic<unsigned long>(0);
  c->pending = new (std::nothrow) std::vector<Pending>();
  if (c->lock == nullptr || c->close_lock == nullptr || c->owner == nullptr || c->pending == nullptr) {
    Py_DECREF(c);
    return PyErr_NoMemory();
  }
  sqlio_db* db = nullptr;
  int rc = 0;
  Py_BEGIN_ALLOW_THREADS
  rc = sqlio_open_v2(file.c_str(), &db, flags, nullptr);
  if (rc == SQLIO_OK) rc = sqlio_busy_timeout(db, timeout_ms);
  Py_END_ALLOW_THREADS
  if (rc != SQLIO_OK) {
    raise_from(db, rc);
    if (db != nullptr) {
      Py_BEGIN_ALLOW_THREADS
      sqlio_close_v2(db);
      Py_END_ALLOW_THREADS
    }
    Py_DECREF(c);
    return nullptr;
  }
  sqlio_extended_result_codes(db, 1);
  c->db = db;
  return reinterpret_cast<PyObject*>(c);
}

// Reject a recursive close or reinitialization before the Python wrapper
// drops the statement cache or detaches the live native handle.
PyObject* connection_check_not_recursive(PyObject* self, PyObject* /*unused*/) {
  if (as_connection(self)->owner->load() == PyThread_get_thread_ident()) return raise_recursive();
  Py_RETURN_NONE;
}

PyObject* connection_close(PyObject* self, PyObject* /*unused*/) {
  ConnectionObject* c = as_connection(self);
  Enter enter(c);
  if (!enter) return enter.refuse();
  if (c->db == nullptr) Py_RETURN_NONE;  // closing twice is no error
  sqlio_db* db = c->db;
  int rc = 0;
  Py_BEGIN_ALLOW_THREADS
  {
    // An interrupt() meanwhile either runs before (on the open connection)
    // or finds it closed; never on a freed one.
    std::lock_guard<std::mutex> guard(*c->close_lock);
    rc = sqlio_close_v2(db);  // deferred until the last statement is finalized
    if (rc == SQLIO_OK) c->db = nullptr;
  }
  Py_END_ALLOW_THREADS
  if (rc != SQLIO_OK) return raise_from(db, rc);
  Py_RETURN_NONE;
}

PyObject* connection_interrupt(PyObject* self, PyObject* /*unused*/) {
  // From any thread, without `lock` (as sqlio_interrupt allows): it must
  // reach a statement running in another thread. close_lock keeps a close
  // from freeing the engine connection under it; the object itself is not
  // freed meanwhile, the caller holding a reference.
  ConnectionObject* c = as_connection(self);
  bool closed = false;
  Py_BEGIN_ALLOW_THREADS  // a close may hold close_lock through a checkpoint
  {
    std::lock_guard<std::mutex> guard(*c->close_lock);
    if (c->db == nullptr) {
      closed = true;
    } else {
      sqlio_interrupt(c->db);
    }
  }
  Py_END_ALLOW_THREADS
  if (closed) return raise_closed();
  Py_RETURN_NONE;
}

// A value of the connection's state, under its lock.
template <typename Get>
PyObject* connection_state(PyObject* self, Get get) {
  ConnectionObject* c = as_connection(self);
  Enter enter(c);
  if (!enter) return enter.refuse();
  if (c->db == nullptr) return raise_closed();
  return get(c->db);
}

PyObject* connection_changes(PyObject* self, PyObject* /*unused*/) {
  return connection_state(self, [](sqlio_db* db) { return PyLong_FromLongLong(sqlio_changes64(db)); });
}

PyObject* connection_total_changes(PyObject* self, PyObject* /*unused*/) {
  return connection_state(self, [](sqlio_db* db) { return PyLong_FromLongLong(sqlio_total_changes64(db)); });
}

PyObject* connection_last_insert_rowid(PyObject* self, PyObject* /*unused*/) {
  return connection_state(self, [](sqlio_db* db) { return PyLong_FromLongLong(sqlio_last_insert_rowid(db)); });
}

PyObject* connection_autocommit(PyObject* self, PyObject* /*unused*/) {
  return connection_state(self, [](sqlio_db* db) { return PyBool_FromLong(sqlio_get_autocommit(db)); });
}

PyObject* connection_txn_state(PyObject* self, PyObject* /*unused*/) {
  return connection_state(self, [](sqlio_db* db) { return PyLong_FromLong(sqlio_txn_state(db, nullptr)); });
}

PyObject* connection_readonly(PyObject* self, PyObject* /*unused*/) {
  return connection_state(self, [](sqlio_db* db) { return PyBool_FromLong(sqlio_db_readonly(db, nullptr) == 1); });
}

PyObject* connection_busy_timeout(PyObject* self, PyObject* arg) {
  const long ms = PyLong_AsLong(arg);
  if (ms == -1 && PyErr_Occurred()) return nullptr;
  if (ms < INT_MIN || ms > INT_MAX) return PyErr_Format(PyExc_OverflowError, "timeout out of range");
  return connection_state(self, [ms](sqlio_db* db) -> PyObject* {
    const int rc = sqlio_busy_timeout(db, static_cast<int>(ms));
    if (rc != SQLIO_OK) return raise_from(db, rc);
    Py_RETURN_NONE;
  });
}

// limit(category, new_value) -> the previous value (new_value < 0 changes nothing).
PyObject* connection_limit(PyObject* self, PyObject* args) {
  int category = 0;
  int value = 0;
  if (!PyArg_ParseTuple(args, "ii:limit", &category, &value)) return nullptr;
  return connection_state(self, [category, value](sqlio_db* db) {
    return PyLong_FromLong(sqlio_limit(db, category, value));
  });
}

// --- Application-defined functions (M6-2) -------------------------------------

// enable_callback_tracebacks(): print a function's exception rather than
// drop it (CPython's sqlite3 module flag).
std::atomic<bool> callback_tracebacks{false};

// A function's argument, as CPython's sqlite3 gives it (_pysqlite_build_py_params).
PyObject* value_to_python(sqlio_value* v) {
  switch (sqlio_value_type(v)) {
    case SQLIO_INTEGER:
      return PyLong_FromLongLong(sqlio_value_int64(v));
    case SQLIO_FLOAT:
      return PyFloat_FromDouble(sqlio_value_double(v));
    case SQLIO_TEXT: {
      const char* text = reinterpret_cast<const char*>(sqlio_value_text(v));
      const int n = sqlio_value_bytes(v);
      return PyUnicode_DecodeUTF8(text != nullptr ? text : "", text != nullptr ? n : 0, "strict");
    }
    case SQLIO_BLOB: {
      const void* blob = sqlio_value_blob(v);
      const int n = sqlio_value_bytes(v);
      return PyBytes_FromStringAndSize(blob != nullptr ? static_cast<const char*>(blob) : "", blob != nullptr ? n : 0);
    }
    default:
      return Py_NewRef(Py_None);
  }
}

// A function's result, as CPython's sqlite3 sets it (_pysqlite_set_result):
// None, an int within 64 bits, a float, a str, a buffer. False for any
// other value or a failed conversion (with or without a Python error).
bool set_result(sqlio_context* ctx, PyObject* r) {
  if (r == Py_None) {
    sqlio_result_null(ctx);
    return true;
  }
  if (PyLong_Check(r)) {
    int overflow = 0;
    const long long v = PyLong_AsLongLongAndOverflow(r, &overflow);
    if (overflow != 0) {
      // As CPython: an OverflowError, which the call reports as
      // SQLITE_TOOBIG (DataError "string or blob too big").
      PyErr_SetString(PyExc_OverflowError, "Python int too large to convert to SQLite INTEGER");
      return false;
    }
    if (v == -1 && PyErr_Occurred() != nullptr) return false;
    sqlio_result_int64(ctx, v);
    return true;
  }
  if (PyFloat_Check(r)) {
    const double d = PyFloat_AsDouble(r);
    if (d == -1.0 && PyErr_Occurred() != nullptr) return false;
    sqlio_result_double(ctx, d);
    return true;
  }
  if (PyUnicode_Check(r)) {
    Py_ssize_t n = 0;
    const char* utf8 = PyUnicode_AsUTF8AndSize(r, &n);
    if (utf8 == nullptr) return false;
    if (n > INT_MAX) {
      sqlio_result_error_toobig(ctx);
      return true;
    }
    sqlio_result_text(ctx, utf8, static_cast<int>(n), SQLIO_TRANSIENT);
    return true;
  }
  if (PyObject_CheckBuffer(r) != 0) {
    Py_buffer view;
    if (PyObject_GetBuffer(r, &view, PyBUF_SIMPLE) < 0) return false;
    if (view.len > INT_MAX) {
      sqlio_result_error_toobig(ctx);
    } else {
      sqlio_result_blob(ctx, view.buf, static_cast<int>(view.len), SQLIO_TRANSIENT);
    }
    PyBuffer_Release(&view);
    return true;
  }
  return false;
}

// The engine calls this while the statement steps, the GIL released: take
// it, call the Python function, give its result or the error CPython gives.
void call_function(sqlio_context* ctx, int argc, sqlio_value** argv) {
  const PyGILState_STATE gil = PyGILState_Ensure();
  PyObject* func = static_cast<PyObject*>(sqlio_user_data(ctx));
  PyObject* args = PyTuple_New(argc);
  bool ok = args != nullptr;
  for (int i = 0; ok && i < argc; ++i) {
    PyObject* v = value_to_python(argv[i]);
    ok = v != nullptr && PyTuple_SetItem(args, i, v) == 0;  // steals v
  }
  PyObject* r = ok ? PyObject_CallObject(func, args) : nullptr;
  Py_XDECREF(args);
  if (r == nullptr || !set_result(ctx, r)) {
    // As CPython's set_sqlite_error: an OverflowError is SQLITE_TOOBIG, a
    // MemoryError SQLITE_NOMEM, anything else the fixed error.
    int code = SQLIO_ERROR;
    if (PyErr_Occurred() != nullptr) {
      if (PyErr_ExceptionMatches(PyExc_OverflowError) != 0) {
        code = SQLIO_TOOBIG;
      } else if (PyErr_ExceptionMatches(PyExc_MemoryError) != 0) {
        code = SQLIO_NOMEM;
      }
      if (callback_tracebacks.load(std::memory_order_relaxed)) {
        PyErr_WriteUnraisable(func);
      } else {
        PyErr_Clear();
      }
    }
    if (code == SQLIO_TOOBIG) {
      sqlio_result_error_toobig(ctx);
    } else if (code == SQLIO_NOMEM) {
      sqlio_result_error_nomem(ctx);
    } else {
      sqlio_result_error(ctx, "user-defined function raised exception", -1);
    }
  }
  Py_XDECREF(r);
  PyGILState_Release(gil);
}

// xDestroy: the engine no longer uses the function.
void release_function(void* app) {
  if (Py_IsInitialized() == 0) return;  // the interpreter is gone: nothing to release
  const PyGILState_STATE gil = PyGILState_Ensure();
  Py_DECREF(static_cast<PyObject*>(app));
  PyGILState_Release(gil);
}

// create_function(name: str, narg: int, func, deterministic: bool) -> int:
// sqlio_create_function_v2's code. func is called as it is, None included:
// CPython's sqlite3 registers None too, so the function fails when called
// (it does not remove the function, whatever its documentation says).
PyObject* connection_create_function(PyObject* self, PyObject* args) {
  ConnectionObject* c = as_connection(self);
  const char* name = nullptr;
  int narg = 0;
  PyObject* func = nullptr;
  int deterministic = 0;
  if (!PyArg_ParseTuple(args, "siO|p:create_function", &name, &narg, &func, &deterministic)) return nullptr;
  Enter enter(c);
  if (!enter) return enter.refuse();
  if (c->db == nullptr) return raise_closed();
  const int flags = SQLIO_UTF8 | (deterministic != 0 ? SQLIO_DETERMINISTIC : 0);
  Py_INCREF(func);  // released by release_function, also when the call fails
  const int rc =
      sqlio_create_function_v2(c->db, name, narg, flags, func, call_function, nullptr, nullptr, release_function);
  return PyLong_FromLong(rc);
}

// An aggregate's xStep and xFinal until M6-8b evaluates aggregates: the
// engine refuses a query calling one, so these never run.
void aggregate_step(sqlio_context* /*ctx*/, int /*argc*/, sqlio_value** /*argv*/) {}
void aggregate_final(sqlio_context* /*ctx*/) {}

// create_aggregate(name: str, n_arg: int, aggregate_class) -> int: registers
// the aggregate with the engine (so it hides a function of that name and
// count, and is BUSY while a statement runs, as in SQLite); the class is
// kept as its pApp for M6-8b.
PyObject* connection_create_aggregate(PyObject* self, PyObject* args) {
  ConnectionObject* c = as_connection(self);
  const char* name = nullptr;
  int n_arg = 0;
  PyObject* cls = nullptr;
  if (!PyArg_ParseTuple(args, "siO:create_aggregate", &name, &n_arg, &cls)) return nullptr;
  Enter enter(c);
  if (!enter) return enter.refuse();
  if (c->db == nullptr) return raise_closed();
  Py_INCREF(cls);  // released by release_function, also when the call fails
  const int rc = sqlio_create_function_v2(c->db, name, n_arg, SQLIO_UTF8, cls, nullptr, aggregate_step,
                                          aggregate_final, release_function);
  return PyLong_FromLong(rc);
}

PyObject* new_statement(ConnectionObject* c, sqlio_stmt* stmt);

// prepare(sql: str) -> (Statement | None, tail: str): the first statement of
// the text (None if there is none) and the text after it.
PyObject* connection_prepare(PyObject* self, PyObject* arg) {
  ConnectionObject* c = as_connection(self);
  if (!PyUnicode_Check(arg)) return PyErr_Format(PyExc_TypeError, "sql must be str");
  Py_ssize_t size = 0;
  const char* utf8 = PyUnicode_AsUTF8AndSize(arg, &size);
  if (utf8 == nullptr) return nullptr;
  if (size > INT_MAX) return raise_error("SQL text too long", kTooBig);
  Enter enter(c);
  if (!enter) return enter.refuse();
  if (c->db == nullptr) return raise_closed();
  // arg is held by the caller for the whole call, so utf8 stays valid.
  sqlio_db* db = c->db;
  sqlio_stmt* stmt = nullptr;
  const char* tail = nullptr;
  int rc = 0;
  Py_BEGIN_ALLOW_THREADS
  rc = sqlio_prepare_v2(db, utf8, static_cast<int>(size), &stmt, &tail);
  Py_END_ALLOW_THREADS
  if (rc != SQLIO_OK) return raise_from(db, rc);
  const Py_ssize_t used = tail != nullptr ? tail - utf8 : size;
  PyObject* rest = PyUnicode_DecodeUTF8(utf8 + used, size - used, "strict");
  if (rest == nullptr) {
    if (stmt != nullptr) sqlio_finalize(stmt);
    return nullptr;
  }
  PyObject* statement = nullptr;
  if (stmt == nullptr) {
    statement = Py_NewRef(Py_None);
  } else {
    statement = new_statement(c, stmt);  // finalizes stmt if it fails
    if (statement == nullptr) {
      Py_DECREF(rest);
      return nullptr;
    }
  }
  PyObject* result = PyTuple_Pack(2, statement, rest);
  Py_DECREF(statement);
  Py_DECREF(rest);
  return result;
}

// executescript(sql: str) -> None: runs each statement of the text in turn,
// stepping each to its end and dropping its rows (as sqlite3_exec), and stops
// at the first error. The GIL is released around each engine call.
PyObject* connection_executescript(PyObject* self, PyObject* arg) {
  ConnectionObject* c = as_connection(self);
  if (!PyUnicode_Check(arg)) return PyErr_Format(PyExc_TypeError, "sql must be str");
  Py_ssize_t size = 0;
  const char* utf8 = PyUnicode_AsUTF8AndSize(arg, &size);
  if (utf8 == nullptr) return nullptr;
  if (size > INT_MAX) return raise_error("SQL text too long", kTooBig);
  Enter enter(c);
  if (!enter) return enter.refuse();
  if (c->db == nullptr) return raise_closed();
  sqlio_db* db = c->db;
  const char* sql = utf8;  // arg is held by the caller for the whole call
  const char* const end = utf8 + size;
  int rc = SQLIO_OK;
  Py_BEGIN_ALLOW_THREADS
  while (rc == SQLIO_OK && sql < end) {
    sqlio_stmt* stmt = nullptr;
    const char* tail = nullptr;
    rc = sqlio_prepare_v2(db, sql, static_cast<int>(end - sql), &stmt, &tail);
    if (rc != SQLIO_OK) break;
    if (stmt != nullptr) {
      do {
        rc = sqlio_step(stmt);
      } while (rc == SQLIO_ROW);
      if (rc == SQLIO_DONE) rc = SQLIO_OK;
      sqlio_finalize(stmt);  // keeps the step's error for errmsg
    }
    if (tail == nullptr || tail <= sql) break;  // no progress: nothing more
    sql = tail;
  }
  Py_END_ALLOW_THREADS
  if (rc != SQLIO_OK) return raise_from(db, rc);
  Py_RETURN_NONE;
}

PyMethodDef kConnectionMethods[] = {
    {"check_not_recursive", connection_check_not_recursive, METH_NOARGS, "Reject a recursive connection call."},
    {"close", connection_close, METH_NOARGS, "Close (once the last statement is finalized)."},
    {"interrupt", connection_interrupt, METH_NOARGS, "Interrupt the running statement (any thread)."},
    {"prepare", connection_prepare, METH_O, "prepare(sql) -> (Statement or None, tail)."},
    {"executescript", connection_executescript, METH_O, "executescript(sql): run every statement of the text."},
    {"changes", connection_changes, METH_NOARGS, "Rows the last statement changed."},
    {"total_changes", connection_total_changes, METH_NOARGS, "Rows changed since the connection opened."},
    {"last_insert_rowid", connection_last_insert_rowid, METH_NOARGS, "The last inserted rowid."},
    {"autocommit", connection_autocommit, METH_NOARGS, "Whether no transaction is open."},
    {"txn_state", connection_txn_state, METH_NOARGS, "0 none, 1 read, 2 write (sqlio_txn_state)."},
    {"readonly", connection_readonly, METH_NOARGS, "Whether the database is read-only for this connection."},
    {"busy_timeout", connection_busy_timeout, METH_O, "Set the busy timeout in milliseconds."},
    {"limit", connection_limit, METH_VARARGS, "limit(category, new_value) -> previous value."},
    {"create_function", connection_create_function, METH_VARARGS,
     "create_function(name, narg, func, deterministic) -> result code."},
    {"create_aggregate", connection_create_aggregate, METH_VARARGS,
     "create_aggregate(name, n_arg, aggregate_class) -> result code."},
    {nullptr, nullptr, 0, nullptr},
};

PyType_Slot kConnectionSlots[] = {
    {Py_tp_dealloc, reinterpret_cast<void*>(connection_dealloc)},
    {Py_tp_methods, kConnectionMethods},
    {Py_tp_doc, const_cast<char*>("An engine connection (sqlio_db); made by connect().")},
    {0, nullptr},
};

PyType_Spec kConnectionSpec = {
    "sqlio._sqlio.Connection",
    static_cast<int>(sizeof(ConnectionObject)),
    0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION,
    kConnectionSlots,
};

// --- Statement ------------------------------------------------------------------

struct StatementObject {
  PyObject_HEAD
  ConnectionObject* connection;  // a strong reference
  sqlio_stmt* stmt;              // nullptr once finalized
  std::vector<Held>* held;       // per parameter, from index 1
};

StatementObject* as_statement(PyObject* self) { return reinterpret_cast<StatementObject*>(self); }

void release_all(StatementObject* s) {
  if (s->held == nullptr) return;
  for (Held& h : *s->held) release(h);
}

// Finalizes the engine statement, then lets its pinned values go; the caller
// holds the connection's lock or the last reference. keep_gil: without
// releasing the GIL (see statement_dealloc).
void finalize(StatementObject* s, bool keep_gil = false) {
  if (s->stmt != nullptr) {
    sqlio_stmt* stmt = s->stmt;
    s->stmt = nullptr;
    if (keep_gil) {
      sqlio_finalize(stmt);
    } else {
      Py_BEGIN_ALLOW_THREADS
      sqlio_finalize(stmt);
      Py_END_ALLOW_THREADS
    }
  }
  release_all(s);
}

void statement_dealloc(PyObject* self) {
  StatementObject* s = as_statement(self);
  ConnectionObject* c = s->connection;
  // No other reference to this statement exists, but its connection may be
  // in use (another thread inside another of its statements, or this thread
  // further up its stack): then it is queued, never waited for.
  //
  // A dealloc runs wherever the last reference goes, outside the DB-API
  // layer's lock: another thread holding that lock may be about to call into
  // the connection. So the finalize keeps the GIL while it holds the
  // connection's lock; were the GIL released, that thread would find the
  // lock taken and fail with "the connection is in use by another thread"
  // where it should only have waited for its own lock. (Keeping the GIL
  // cannot deadlock: an engine call that takes the GIL back before it
  // returns, a registered function's call (M6-2), holds no engine latch or
  // mutex then, only its own connection's lock, which this dealloc did
  // not get: it queues the statement instead.)
  if (c != nullptr) {
    Enter enter(c, /*keep_gil=*/true);
    if (enter) {
      finalize(s, /*keep_gil=*/true);
    } else {
      try {
        c->pending->push_back(Pending{s->stmt, s->held});
        s->stmt = nullptr;
        s->held = nullptr;  // the connection's now
      } catch (const std::bad_alloc&) {
        // Out of memory: the engine statement and its pins are leaked, as
        // finalizing or releasing them now could free what the engine reads.
        s->stmt = nullptr;
        s->held = nullptr;
      }
    }
  } else {
    finalize(s);
  }
  delete s->held;
  s->held = nullptr;
  Py_CLEAR(s->connection);
  free_object(self);
}

PyObject* new_statement(ConnectionObject* c, sqlio_stmt* stmt) {
  auto* s = reinterpret_cast<StatementObject*>(PyType_GenericAlloc(g_statement, 0));
  if (s == nullptr) {
    sqlio_finalize(stmt);
    return nullptr;
  }
  s->connection = reinterpret_cast<ConnectionObject*>(Py_NewRef(reinterpret_cast<PyObject*>(c)));
  s->stmt = stmt;
  s->held = new (std::nothrow) std::vector<Held>();
  if (s->held == nullptr) {
    Py_DECREF(s);  // finalizes stmt
    return PyErr_NoMemory();
  }
  const int count = sqlio_bind_parameter_count(stmt);
  try {
    s->held->resize(static_cast<std::size_t>(count > 0 ? count : 0) + 1);
  } catch (const std::bad_alloc&) {
    Py_DECREF(s);
    return PyErr_NoMemory();
  }
  return reinterpret_cast<PyObject*>(s);
}

// Whether the statement may be used (its connection's lock held by the
// caller): not finalized, its connection open. Raises if not.
bool usable(StatementObject* s) {
  if (s->stmt == nullptr) {
    raise_finalized();
    return false;
  }
  if (s->connection->db == nullptr) {
    raise_closed();
    return false;
  }
  return true;
}

// bind(index: int, value, transient_blob=False) -> None. Adapter output
// buffers may be refilled or resized as soon as this call returns.
PyObject* statement_bind(PyObject* self, PyObject* args) {
  StatementObject* s = as_statement(self);
  int index = 0;
  PyObject* value = nullptr;
  int transient_blob = 0;
  if (!PyArg_ParseTuple(args, "iO|p:bind", &index, &value, &transient_blob)) return nullptr;
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  sqlio_db* db = s->connection->db;
  if (index < 1 || static_cast<std::size_t>(index) >= s->held->size()) {
    return raise_error("bind index out of range", kRange);
  }
  Held& slot = (*s->held)[static_cast<std::size_t>(index)];
  int rc = SQLIO_OK;
  if (value == Py_None) {
    rc = sqlio_bind_null(s->stmt, index);
    if (rc == SQLIO_OK) release(slot);
  } else if (PyLong_Check(value)) {  // bool too: 0 or 1, as sqlite3
    int overflow = 0;
    const long long v = PyLong_AsLongLongAndOverflow(value, &overflow);
    if (overflow != 0) return PyErr_Format(PyExc_OverflowError, "Python int too large to convert to SQLite INTEGER");
    if (v == -1 && PyErr_Occurred()) return nullptr;
    rc = sqlio_bind_int64(s->stmt, index, v);
    if (rc == SQLIO_OK) release(slot);
  } else if (PyFloat_Check(value)) {
    const double v = PyFloat_AsDouble(value);
    if (v == -1.0 && PyErr_Occurred()) return nullptr;
    rc = sqlio_bind_double(s->stmt, index, v);
    if (rc == SQLIO_OK) release(slot);
  } else if (PyUnicode_Check(value)) {
    Py_ssize_t size = 0;
    const char* utf8 = PyUnicode_AsUTF8AndSize(value, &size);
    if (utf8 == nullptr) return nullptr;
    if (size > INT_MAX) return raise_error("string or blob too big", kTooBig);
    rc = sqlio_bind_text(s->stmt, index, utf8, static_cast<int>(size), SQLIO_STATIC);
    if (rc == SQLIO_OK) {  // the str stays alive while the engine may read it
      release(slot);
      slot.object = Py_NewRef(value);
    }
  } else if (PyObject_CheckBuffer(value)) {
    Py_buffer view{};
    if (PyObject_GetBuffer(value, &view, PyBUF_SIMPLE) < 0) return nullptr;
    if (view.len > INT_MAX) {
      PyBuffer_Release(&view);
      return raise_error("string or blob too big", kTooBig);
    }
    rc = sqlio_bind_blob(s->stmt, index, view.len > 0 ? view.buf : "", static_cast<int>(view.len),
                         transient_blob ? SQLIO_TRANSIENT : SQLIO_STATIC);
    if (rc == SQLIO_OK) release(slot);
    if (rc == SQLIO_OK && !transient_blob) {  // keep a static binding's exporter alive
      slot.view = view;
      slot.object = view.obj;
      slot.is_buffer = true;
    } else {
      PyBuffer_Release(&view);
    }
  } else {
    PyObject* name = PyObject_GetAttrString(reinterpret_cast<PyObject*>(Py_TYPE(value)), "__name__");
    if (name == nullptr) return nullptr;
    PyErr_Format(PyExc_TypeError, "type '%U' is not supported", name);
    Py_DECREF(name);
    return nullptr;
  }
  if (rc != SQLIO_OK) return raise_from(db, rc);
  Py_RETURN_NONE;
}

PyObject* statement_clear_bindings(PyObject* self, PyObject* /*unused*/) {
  StatementObject* s = as_statement(self);
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  const int rc = sqlio_clear_bindings(s->stmt);
  if (rc != SQLIO_OK) return raise_from(s->connection->db, rc);
  release_all(s);
  Py_RETURN_NONE;
}

// parameter_name(index) -> str or None: the parameter's name with its
// prefix (":a", "?3"), None for one numbered only by "?" or out of range.
PyObject* statement_parameter_name(PyObject* self, PyObject* arg) {
  StatementObject* s = as_statement(self);
  int overflow = 0;
  const long long index = PyLong_AsLongLongAndOverflow(arg, &overflow);
  if (index == -1 && PyErr_Occurred()) return nullptr;
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  if (overflow != 0 || index < INT_MIN || index > INT_MAX) Py_RETURN_NONE;  // no such parameter
  const char* name = sqlio_bind_parameter_name(s->stmt, static_cast<int>(index));
  if (name == nullptr) Py_RETURN_NONE;
  return PyUnicode_DecodeUTF8(name, static_cast<Py_ssize_t>(std::strlen(name)), "strict");
}

PyObject* statement_parameter_count(PyObject* self, PyObject* /*unused*/) {
  StatementObject* s = as_statement(self);
  if (s->stmt == nullptr) return raise_finalized();
  return PyLong_FromSsize_t(static_cast<Py_ssize_t>(s->held->size()) - 1);
}

// step() -> True with a row, False when done.
PyObject* statement_step(PyObject* self, PyObject* /*unused*/) {
  StatementObject* s = as_statement(self);
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  sqlio_stmt* stmt = s->stmt;
  int rc = 0;
  Py_BEGIN_ALLOW_THREADS
  rc = sqlio_step(stmt);
  Py_END_ALLOW_THREADS
  if (rc == SQLIO_ROW) Py_RETURN_TRUE;
  if (rc == SQLIO_DONE) Py_RETURN_FALSE;
  return raise_from(s->connection->db, rc);
}

PyObject* statement_reset(PyObject* self, PyObject* /*unused*/) {
  StatementObject* s = as_statement(self);
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  sqlio_stmt* stmt = s->stmt;
  Py_BEGIN_ALLOW_THREADS
  // As SQLite, reset reports the last step's error again (already raised by
  // that step); the statement is reset either way.
  (void)sqlio_reset(stmt);
  Py_END_ALLOW_THREADS
  Py_RETURN_NONE;
}

PyObject* statement_finalize(PyObject* self, PyObject* /*unused*/) {
  StatementObject* s = as_statement(self);
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  finalize(s);  // also after the connection's close: it lets the close finish
  Py_RETURN_NONE;
}

// A column of the current row: TEXT as str, or as bytes when raw_text (for
// the DB-API layer's text_factory).
PyObject* column_value(sqlio_stmt* stmt, int i, bool raw_text) {
  switch (sqlio_column_type(stmt, i)) {
    case SQLIO_INTEGER:
      return PyLong_FromLongLong(sqlio_column_int64(stmt, i));
    case SQLIO_FLOAT:
      return PyFloat_FromDouble(sqlio_column_double(stmt, i));
    case SQLIO_TEXT: {
      const char* text = reinterpret_cast<const char*>(sqlio_column_text(stmt, i));
      const int n = sqlio_column_bytes(stmt, i);
      if (raw_text) return PyBytes_FromStringAndSize(text != nullptr ? text : "", text != nullptr ? n : 0);
      return PyUnicode_DecodeUTF8(text != nullptr ? text : "", text != nullptr ? n : 0, "strict");
    }
    case SQLIO_BLOB: {
      const void* blob = sqlio_column_blob(stmt, i);
      const int n = sqlio_column_bytes(stmt, i);
      return PyBytes_FromStringAndSize(blob != nullptr ? static_cast<const char*>(blob) : "", blob != nullptr ? n : 0);
    }
    default:
      return Py_NewRef(Py_None);
  }
}

// row(raw_text=False) -> tuple: the current row's values (int, float, str,
// bytes, None); TEXT as bytes when raw_text.
PyObject* statement_row(PyObject* self, PyObject* args) {
  StatementObject* s = as_statement(self);
  int raw_text = 0;
  if (!PyArg_ParseTuple(args, "|p:row", &raw_text)) return nullptr;
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  const int n = sqlio_column_count(s->stmt);
  PyObject* row = PyTuple_New(n);
  if (row == nullptr) return nullptr;
  for (int i = 0; i < n; ++i) {
    PyObject* v = column_value(s->stmt, i, raw_text != 0);
    if (v == nullptr) {
      Py_DECREF(row);
      return nullptr;
    }
    PyTuple_SetItem(row, i, v);  // steals v
  }
  return row;
}

// column_decltypes() -> tuple of str | None: sqlio_column_decltype (M6-2b).
PyObject* statement_column_decltypes(PyObject* self, PyObject* /*unused*/) {
  StatementObject* s = as_statement(self);
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  const int n = sqlio_column_count(s->stmt);
  PyObject* types = PyTuple_New(n);
  if (types == nullptr) return nullptr;
  for (int i = 0; i < n; ++i) {
    const char* t = sqlio_column_decltype(s->stmt, i);
    PyObject* v = t == nullptr ? Py_NewRef(Py_None)
                               : PyUnicode_DecodeUTF8(t, static_cast<Py_ssize_t>(std::strlen(t)), "strict");
    if (v == nullptr) {
      Py_DECREF(types);
      return nullptr;
    }
    PyTuple_SetItem(types, i, v);
  }
  return types;
}

// column_bytes(i) -> bytes | None: the current row's value as bytes, a
// number as its text (sqlio_column_blob), None for NULL and for an empty
// value: what CPython gives a converter (_pysqlite_fetch_one_row, which
// takes a NULL sqlite3_column_blob as None, MemoryError on SQLITE_NOMEM).
PyObject* statement_column_bytes(PyObject* self, PyObject* arg) {
  StatementObject* s = as_statement(self);
  const long i = PyLong_AsLong(arg);
  if (i == -1 && PyErr_Occurred() != nullptr) return nullptr;
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  if (i < 0 || i >= sqlio_column_count(s->stmt)) return PyErr_Format(PyExc_IndexError, "column out of range");
  const int column = static_cast<int>(i);
  const void* blob = sqlio_column_blob(s->stmt, column);
  if (blob == nullptr) {
    if (sqlio_errcode(s->connection->db) == SQLIO_NOMEM) return PyErr_NoMemory();
    Py_RETURN_NONE;
  }
  const int n = sqlio_column_bytes(s->stmt, column);
  return PyBytes_FromStringAndSize(static_cast<const char*>(blob), n);
}

// column_types() -> tuple of int: the current row's value types (SQLIO_INTEGER,
// SQLIO_FLOAT, SQLIO_TEXT, SQLIO_BLOB or SQLIO_NULL).
PyObject* statement_column_types(PyObject* self, PyObject* /*unused*/) {
  StatementObject* s = as_statement(self);
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  const int n = sqlio_column_count(s->stmt);
  PyObject* types = PyTuple_New(n);
  if (types == nullptr) return nullptr;
  for (int i = 0; i < n; ++i) {
    PyObject* v = PyLong_FromLong(sqlio_column_type(s->stmt, i));
    if (v == nullptr) {
      Py_DECREF(types);
      return nullptr;
    }
    PyTuple_SetItem(types, i, v);
  }
  return types;
}

PyObject* statement_column_count(PyObject* self, PyObject* /*unused*/) {
  StatementObject* s = as_statement(self);
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  return PyLong_FromLong(sqlio_column_count(s->stmt));
}

// column_names() -> tuple of str.
PyObject* statement_column_names(PyObject* self, PyObject* /*unused*/) {
  StatementObject* s = as_statement(self);
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  const int n = sqlio_column_count(s->stmt);
  PyObject* names = PyTuple_New(n);
  if (names == nullptr) return nullptr;
  for (int i = 0; i < n; ++i) {
    const char* name = sqlio_column_name(s->stmt, i);
    if (name == nullptr) name = "";
    PyObject* v = PyUnicode_DecodeUTF8(name, static_cast<Py_ssize_t>(std::strlen(name)), "strict");
    if (v == nullptr) {
      Py_DECREF(names);
      return nullptr;
    }
    PyTuple_SetItem(names, i, v);
  }
  return names;
}

PyObject* statement_readonly(PyObject* self, PyObject* /*unused*/) {
  StatementObject* s = as_statement(self);
  Enter enter(s->connection);
  if (!enter) return enter.refuse();
  if (!usable(s)) return nullptr;
  return PyBool_FromLong(sqlio_stmt_readonly(s->stmt));
}

PyMethodDef kStatementMethods[] = {
    {"bind", statement_bind, METH_VARARGS, "bind(index, value): None, int, float, str or a buffer."},
    {"clear_bindings", statement_clear_bindings, METH_NOARGS, "Set every parameter to NULL."},
    {"parameter_count", statement_parameter_count, METH_NOARGS, "How many parameters it has."},
    {"parameter_name", statement_parameter_name, METH_O, "parameter_name(index) -> its name, or None."},
    {"step", statement_step, METH_NOARGS, "step() -> True with a row, False when done."},
    {"row", statement_row, METH_VARARGS, "row(raw_text=False): the current row as a tuple (TEXT as bytes if raw_text)."},
    {"column_types", statement_column_types, METH_NOARGS, "The current row's value types (SQLIO_INTEGER ... SQLIO_NULL)."},
    {"column_count", statement_column_count, METH_NOARGS, "How many result columns it has."},
    {"column_names", statement_column_names, METH_NOARGS, "The result columns' names."},
    {"column_decltypes", statement_column_decltypes, METH_NOARGS, "The result columns' declared types (or None)."},
    {"column_bytes", statement_column_bytes, METH_O, "column_bytes(i) -> the value as bytes, None for NULL."},
    {"readonly", statement_readonly, METH_NOARGS, "Whether it writes nothing."},
    {"reset", statement_reset, METH_NOARGS, "Reset it to run again (bindings kept)."},
    {"finalize", statement_finalize, METH_NOARGS, "Free it (also allowed after the connection's close)."},
    {nullptr, nullptr, 0, nullptr},
};

PyType_Slot kStatementSlots[] = {
    {Py_tp_dealloc, reinterpret_cast<void*>(statement_dealloc)},
    {Py_tp_methods, kStatementMethods},
    {Py_tp_doc, const_cast<char*>("A prepared statement (sqlio_stmt); made by Connection.prepare().")},
    {0, nullptr},
};

PyType_Spec kStatementSpec = {
    "sqlio._sqlio.Statement",
    static_cast<int>(sizeof(StatementObject)),
    0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION,
    kStatementSlots,
};

// --- Module ---------------------------------------------------------------------

PyObject* libversion(PyObject* /*module*/, PyObject* /*unused*/) {
  return PyUnicode_FromString(sqlio_libversion());
}

PyObject* sourceid(PyObject* /*module*/, PyObject* /*unused*/) {
  return PyUnicode_FromString(sqlio_sourceid());
}

// is_sequence(obj) -> bool: PySequence_Check, as CPython's bind_parameters
// tells a sequence of parameters from a mapping.
PyObject* is_sequence(PyObject* /*module*/, PyObject* arg) { return PyBool_FromLong(PySequence_Check(arg)); }

#if defined(SQLIO_TEST_POINTS) && SQLIO_TEST_POINTS
// _test_fail_syncs(count, hold_ms=0): the next `count` WAL syncs fail as a
// sync that threw does, so the commit's outcome is unknown (IOERR_FSYNC); with
// `hold_ms`, every sync first waits that long (without the GIL), so other
// commits queue behind it and other threads run meanwhile. (0, 0) removes the
// handler. Test builds only (roadmap M5-7: an unknown outcome is never
// reported as success); wheels, built without test points, have no such
// function.
std::atomic<long> g_failing_syncs{0};
std::atomic<long> g_sync_hold_ms{0};
sqlio::test_points::ScopedHandler* g_sync_handler = nullptr;  // under the GIL

PyObject* test_fail_syncs(PyObject* /*module*/, PyObject* args) {
  long count = 0;
  long hold_ms = 0;
  if (!PyArg_ParseTuple(args, "l|l:_test_fail_syncs", &count, &hold_ms)) return nullptr;
  g_failing_syncs.store(count > 0 ? count : 0);
  g_sync_hold_ms.store(hold_ms > 0 ? hold_ms : 0);
  if (count <= 0 && hold_ms <= 0) {
    if (g_sync_handler != nullptr) {
      sqlio::test_points::ScopedHandler* handler = g_sync_handler;
      g_sync_handler = nullptr;
      Py_BEGIN_ALLOW_THREADS  // its destructor waits for handlers still running
      delete handler;
      Py_END_ALLOW_THREADS
    }
    Py_RETURN_NONE;
  }
  if (g_sync_handler == nullptr) {
    try {
      g_sync_handler = new sqlio::test_points::ScopedHandler("storage.wal.sync.leading", [] {
        const long hold = g_sync_hold_ms.load();
        if (hold > 0) std::this_thread::sleep_for(std::chrono::milliseconds(hold));
        long left = g_failing_syncs.load();
        while (left > 0 && !g_failing_syncs.compare_exchange_weak(left, left - 1)) {
        }
        if (left > 0) throw std::runtime_error("injected sync failure");
      });
    } catch (const std::bad_alloc&) {
      return PyErr_NoMemory();
    }
  }
  Py_RETURN_NONE;
}
#endif

// complete(sql: str) -> bool, as sqlite3_complete.
PyObject* complete(PyObject* /*module*/, PyObject* arg) {
  if (!PyUnicode_Check(arg)) return PyErr_Format(PyExc_TypeError, "sql must be str");
  Py_ssize_t size = 0;
  const char* utf8 = PyUnicode_AsUTF8AndSize(arg, &size);
  if (utf8 == nullptr) return nullptr;
  return PyBool_FromLong(sqlio_complete(utf8));  // stops at a NUL, as the C string does
}

PyObject* errstr(PyObject* /*module*/, PyObject* arg) {
  const long code = PyLong_AsLong(arg);
  if (code == -1 && PyErr_Occurred()) return nullptr;
  if (code < INT_MIN || code > INT_MAX) return PyErr_Format(PyExc_OverflowError, "code out of range");
  return PyUnicode_FromString(sqlio_errstr(static_cast<int>(code)));
}

PyObject* enable_callback_tracebacks(PyObject* /*module*/, PyObject* flag) {
  const int on = PyObject_IsTrue(flag);
  if (on < 0) return nullptr;
  callback_tracebacks.store(on != 0, std::memory_order_relaxed);
  Py_RETURN_NONE;
}

PyMethodDef kMethods[] = {
    {"connect", connect, METH_VARARGS, "connect(path, flags, timeout_ms) -> Connection."},
    {"libversion", libversion, METH_NOARGS, "The engine's version, as sqlio_libversion()."},
    {"sourceid", sourceid, METH_NOARGS, "The engine's source id, as sqlio_sourceid()."},
    {"errstr", errstr, METH_O, "The English text of a result code (sqlio_errstr)."},
    {"complete", complete, METH_O, "complete(sql) -> whether it ends with a complete statement."},
    {"is_sequence", is_sequence, METH_O, "is_sequence(obj) -> PySequence_Check(obj)."},
    {"enable_callback_tracebacks", enable_callback_tracebacks, METH_O,
     "enable_callback_tracebacks(flag): print the exceptions of functions."},
#if defined(SQLIO_TEST_POINTS) && SQLIO_TEST_POINTS
    {"_test_fail_syncs", test_fail_syncs, METH_VARARGS,
     "_test_fail_syncs(count, hold_ms=0): fail the next count WAL syncs, hold each (tests)."},
#endif
    {nullptr, nullptr, 0, nullptr},
};

int exec_module(PyObject* module) {
  if (g_error != nullptr) {
    PyErr_SetString(PyExc_ImportError, "sqlio._sqlio cannot be initialized twice in one process");
    return -1;
  }
  g_error = PyErr_NewExceptionWithDoc("sqlio._sqlio.Error",
                                      "An engine error; sqlite_errorcode holds its extended result code.",
                                      PyExc_Exception, nullptr);
  if (g_error == nullptr) return -1;
  if (PyModule_AddObjectRef(module, "Error", g_error) < 0) return -1;
  g_connection = reinterpret_cast<PyTypeObject*>(PyType_FromSpec(&kConnectionSpec));
  if (g_connection == nullptr) return -1;
  if (PyModule_AddObjectRef(module, "Connection", reinterpret_cast<PyObject*>(g_connection)) < 0) return -1;
  g_statement = reinterpret_cast<PyTypeObject*>(PyType_FromSpec(&kStatementSpec));
  if (g_statement == nullptr) return -1;
  if (PyModule_AddObjectRef(module, "Statement", reinterpret_cast<PyObject*>(g_statement)) < 0) return -1;
  const struct {
    const char* name;
    long value;
  } constants[] = {
      {"OPEN_READONLY", SQLIO_OPEN_READONLY}, {"OPEN_READWRITE", SQLIO_OPEN_READWRITE},
      {"OPEN_CREATE", SQLIO_OPEN_CREATE},     {"OPEN_URI", SQLIO_OPEN_URI},
      {"OPEN_MEMORY", SQLIO_OPEN_MEMORY},     {"TXN_NONE", SQLIO_TXN_NONE},
      {"TXN_READ", SQLIO_TXN_READ},           {"TXN_WRITE", SQLIO_TXN_WRITE},
      {"INTEGER", SQLIO_INTEGER},             {"FLOAT", SQLIO_FLOAT},
      {"TEXT", SQLIO_TEXT},                   {"BLOB", SQLIO_BLOB},
      {"NULL", SQLIO_NULL},                   {"LIMIT_SQL_LENGTH", SQLIO_LIMIT_SQL_LENGTH},
  };
  for (const auto& c : constants) {
    if (PyModule_AddIntConstant(module, c.name, c.value) < 0) return -1;
  }
  return 0;
}

PyModuleDef_Slot kSlots[] = {
    {Py_mod_exec, reinterpret_cast<void*>(exec_module)},
    {0, nullptr},
};

PyModuleDef kModule = {
    PyModuleDef_HEAD_INIT,
    "_sqlio",
    "The native part of sqlio: the engine's C ABI for the Python layer.",
    0,
    kMethods,
    kSlots,
    nullptr,
    nullptr,
    nullptr,
};

}  // namespace

PyMODINIT_FUNC PyInit__sqlio(void) { return PyModuleDef_Init(&kModule); }
