/*
** sqlio C API (FR-API-01, ADR-0010, ADR-0008).
**
** The functions take SQLite's names after the sqlio_ prefix and behave
** as their SQLite 3.55.0 namesakes, except where this header says
** otherwise; the result codes have SQLite's numeric values. Valid C99 and
** C++17. All text is UTF-8.
**
** Differences from SQLite (see also docs/sql/spec.md section 9):
** - Concurrent writers: connections to one file in one process share one
**   engine, and their transactions run at the same time (MVCC). A plain
**   BEGIN transaction whose COMMIT conflicts with another transaction's
**   gets SQLIO_BUSY_SNAPSHOT and is rolled back; BEGIN IMMEDIATE and
**   BEGIN EXCLUSIVE take the exclusive-writer token and never conflict.
**   An autocommit statement that conflicts is run again, up to 10 times
**   within the busy timeout (5000 ms by default, where SQLite's is 0),
**   then fails with SQLIO_BUSY_SNAPSHOT; it never fails having
**   changed anything.
** - sqlio_txn_state reports SQLIO_TXN_READ from BEGIN on (the
**   snapshot is taken then) and SQLIO_TXN_WRITE from BEGIN IMMEDIATE.
** - A connection is used by one thread at a time: a call that enters
**   while another thread is inside a call on the same connection (or one
**   of its statements) returns SQLIO_MISUSE and changes nothing.
**   sqlio_interrupt may be called from any thread.
** - Connections to one file share its engine: a connection opened
**   read-only shares an engine open for writing (the connection stays
**   read-only); a connection opened for writing while the file's engine
**   is open read-only in this process fails with SQLIO_BUSY.
** - ":memory:", "" and SQLIO_OPEN_MEMORY open a private in-memory
**   database (at most 1 GiB). With SQLIO_OPEN_URI and cache=shared, a
**   named one ("file:<name>?mode=memory&cache=shared") is shared by every
**   connection of the process to that name and goes with the last of
**   them; its connections share one engine, as a file's do, under MVCC
**   rather than SQLite's shared-cache table locks. cache=shared on a file
**   is refused with SQLIO_ERROR.
** - Error messages are fixed texts; they never contain SQL text, values,
**   names or paths.
** - A file that cannot be opened for writing is SQLIO_CANTOPEN; SQLite
**   would open it read-only instead.
** - Functions that return a value (column_*, changes64, txn_state, ...)
**   give 0, NULL or -1 while another thread is inside a call on the
**   connection; errcode, extended_errcode and errmsg always answer.
**
** Result codes. The functions and sqlio_errcode give the primary code
** (SQLIO_BUSY) unless the connection was opened with
** SQLIO_OPEN_EXRESCODE or sqlio_extended_result_codes(db, 1) was
** called; sqlio_extended_errcode always gives the extended code. The
** extended codes sqlio reports:
** - SQLIO_BUSY_SNAPSHOT: a commit conflicted (CONFLICT);
**   SQLIO_BUSY: a wait timed out (BUSY_TIMEOUT);
** - SQLIO_ABORT: the snapshot expired (SNAPSHOT_TOO_OLD);
**   SQLIO_ABORT_ROLLBACK: a SELECT's transaction was rolled back;
** - SQLIO_IOERR: an I/O error with a known outcome (nothing was
**   committed); SQLIO_IOERR_FSYNC: a COMMIT whose outcome is unknown:
**   it was written but not made durable, so it may or may not survive a
**   crash (COMMIT_OUTCOME_UNKNOWN);
** - SQLIO_CONSTRAINT_PRIMARYKEY, SQLIO_CONSTRAINT_ROWID;
** - SQLIO_READONLY: a write on a read-only connection or on a file
**   sqlio cannot write;
** - SQLIO_TOOBIG, SQLIO_RANGE, SQLIO_MISMATCH, SQLIO_FULL,
**   SQLIO_CORRUPT, SQLIO_NOTADB, SQLIO_CANTOPEN,
**   SQLIO_INTERRUPT, SQLIO_NOMEM, SQLIO_MISUSE, SQLIO_PERM
**   (a URI asking for more access than the flags allow), SQLIO_ERROR
**   (SQL errors, and features outside sqlio's subset).
*/
#ifndef SQLIO_SQLIO_H
#define SQLIO_SQLIO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#if defined(SQLIO_C_EXPORTS)
#define SQLIO_API __declspec(dllexport)
#else
#define SQLIO_API
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define SQLIO_API __attribute__((visibility("default")))
#else
#define SQLIO_API
#endif

typedef struct sqlio_db sqlio_db;
typedef struct sqlio_stmt sqlio_stmt;
typedef int64_t sqlio_int64;
typedef void (*sqlio_destructor_type)(void*);

/* bind_text and bind_blob: the caller keeps the value alive until the
** statement is finalized or rebound (STATIC), sqlio copies it
** (TRANSIENT), or the function given is called once sqlio no longer
** needs it (sqlio copies the value and calls it before returning). */
#define SQLIO_STATIC ((sqlio_destructor_type)0)
#define SQLIO_TRANSIENT ((sqlio_destructor_type)-1)

/* Primary result codes (SQLite's values). */
#define SQLIO_OK 0
#define SQLIO_ERROR 1
#define SQLIO_INTERNAL 2
#define SQLIO_PERM 3
#define SQLIO_ABORT 4
#define SQLIO_BUSY 5
#define SQLIO_LOCKED 6
#define SQLIO_NOMEM 7
#define SQLIO_READONLY 8
#define SQLIO_INTERRUPT 9
#define SQLIO_IOERR 10
#define SQLIO_CORRUPT 11
#define SQLIO_NOTFOUND 12
#define SQLIO_FULL 13
#define SQLIO_CANTOPEN 14
#define SQLIO_PROTOCOL 15
#define SQLIO_EMPTY 16
#define SQLIO_SCHEMA 17
#define SQLIO_TOOBIG 18
#define SQLIO_CONSTRAINT 19
#define SQLIO_MISMATCH 20
#define SQLIO_MISUSE 21
#define SQLIO_NOLFS 22
#define SQLIO_AUTH 23
#define SQLIO_FORMAT 24
#define SQLIO_RANGE 25
#define SQLIO_NOTADB 26
#define SQLIO_NOTICE 27
#define SQLIO_WARNING 28
#define SQLIO_ROW 100
#define SQLIO_DONE 101

/* The extended result codes sqlio reports (SQLite's values). */
#define SQLIO_ABORT_ROLLBACK (SQLIO_ABORT | (2 << 8))
#define SQLIO_BUSY_SNAPSHOT (SQLIO_BUSY | (2 << 8))
#define SQLIO_IOERR_FSYNC (SQLIO_IOERR | (4 << 8))
#define SQLIO_CONSTRAINT_PRIMARYKEY (SQLIO_CONSTRAINT | (6 << 8))
#define SQLIO_CONSTRAINT_ROWID (SQLIO_CONSTRAINT | (10 << 8))

/* sqlio_open_v2 flags: READONLY, READWRITE or READWRITE | CREATE, with
** any of the others. URI takes "file:" names as URIs (mode=ro, rw, rwc
** and memory; vfs must be absent; cache=private; other parameters are
** ignored). NOMUTEX and PRIVATECACHE are what sqlio does anyway; any
** other flag is SQLIO_MISUSE. */
#define SQLIO_OPEN_READONLY 0x00000001
#define SQLIO_OPEN_READWRITE 0x00000002
#define SQLIO_OPEN_CREATE 0x00000004
#define SQLIO_OPEN_URI 0x00000040
#define SQLIO_OPEN_MEMORY 0x00000080
#define SQLIO_OPEN_NOMUTEX 0x00008000
#define SQLIO_OPEN_PRIVATECACHE 0x00040000
#define SQLIO_OPEN_EXRESCODE 0x02000000

/* Column types. */
#define SQLIO_INTEGER 1
#define SQLIO_FLOAT 2
#define SQLIO_TEXT 3
#define SQLIO_BLOB 4
#define SQLIO_NULL 5

/* sqlio_txn_state. */
#define SQLIO_TXN_NONE 0
#define SQLIO_TXN_READ 1
#define SQLIO_TXN_WRITE 2

/* sqlio_limit categories (SQLite's). LENGTH bounds bound values;
** SQL_LENGTH, COLUMN, EXPR_DEPTH, FUNCTION_ARG and VARIABLE_NUMBER bound
** texts prepared afterwards; the others are kept and reported but have
** nothing to bound in sqlio yet. */
#define SQLIO_LIMIT_LENGTH 0
#define SQLIO_LIMIT_SQL_LENGTH 1
#define SQLIO_LIMIT_COLUMN 2
#define SQLIO_LIMIT_EXPR_DEPTH 3
#define SQLIO_LIMIT_COMPOUND_SELECT 4
#define SQLIO_LIMIT_VDBE_OP 5
#define SQLIO_LIMIT_FUNCTION_ARG 6
#define SQLIO_LIMIT_ATTACHED 7
#define SQLIO_LIMIT_LIKE_PATTERN_LENGTH 8
#define SQLIO_LIMIT_VARIABLE_NUMBER 9
#define SQLIO_LIMIT_TRIGGER_DEPTH 10
#define SQLIO_LIMIT_WORKER_THREADS 11
#define SQLIO_LIMIT_PARSER_DEPTH 12
#define SQLIO_LIMIT_SCHEMA 13
#define SQLIO_LIMIT_TRIGGER_STEPS 14
#define SQLIO_LIMIT_CTES 15

/* Connections. vfs must be NULL. As in SQLite, *db is set even when the
** open fails (except for SQLIO_NOMEM, or db == NULL): its errcode and
** errmsg say why, and it must be closed. */
SQLIO_API int sqlio_open_v2(const char* filename, sqlio_db** db, int flags, const char* vfs);
/* SQLIO_BUSY while statements of the connection are not finalized. */
SQLIO_API int sqlio_close(sqlio_db* db);
/* Closes once the last statement of the connection is finalized. */
SQLIO_API int sqlio_close_v2(sqlio_db* db);

/* Statements. nbyte < 0 reads up to the NUL; *tail (if given) points after
** the statement. An empty text gives *stmt == NULL and SQLIO_OK. */
SQLIO_API int sqlio_prepare_v2(sqlio_db* db, const char* sql, int nbyte, sqlio_stmt** stmt,
                                       const char** tail);
SQLIO_API int sqlio_step(sqlio_stmt* stmt);
SQLIO_API int sqlio_reset(sqlio_stmt* stmt);
SQLIO_API int sqlio_finalize(sqlio_stmt* stmt);
SQLIO_API int sqlio_stmt_readonly(sqlio_stmt* stmt);

/* Parameters, from 1. */
SQLIO_API int sqlio_bind_null(sqlio_stmt* stmt, int index);
SQLIO_API int sqlio_bind_int64(sqlio_stmt* stmt, int index, sqlio_int64 value);
SQLIO_API int sqlio_bind_double(sqlio_stmt* stmt, int index, double value);
/* n < 0: up to the NUL. */
SQLIO_API int sqlio_bind_text(sqlio_stmt* stmt, int index, const char* value, int n,
                                      sqlio_destructor_type destructor);
/* n must not be negative. */
SQLIO_API int sqlio_bind_blob(sqlio_stmt* stmt, int index, const void* value, int n,
                                      sqlio_destructor_type destructor);
SQLIO_API int sqlio_bind_parameter_count(sqlio_stmt* stmt);
/* A parameter's name with its prefix (":a", "@a", "$a", "#a", "?NNN"), or
** NULL for one numbered only by "?" or out of range; valid while the
** statement lives. Its number from its name (prefix included), 0 if none. */
SQLIO_API const char* sqlio_bind_parameter_name(sqlio_stmt* stmt, int index);
SQLIO_API int sqlio_bind_parameter_index(sqlio_stmt* stmt, const char* name);
SQLIO_API int sqlio_clear_bindings(sqlio_stmt* stmt);

/* Result columns, from 0. Pointers stay valid until the next step, reset
** or finalize of the statement, or a conversion of the same column. */
SQLIO_API int sqlio_column_count(sqlio_stmt* stmt);
/* The declared type of a result column that is a table's column, as
** SQLite keeps it (a standard type name such as INTEGER in upper case,
** others as written); "INTEGER" for the rowid and its INTEGER PRIMARY KEY;
** NULL for an expression or a column without a type (M6-2b;
** sqlite3_column_decltype). Valid until the statement is finalized or
** prepared again for a changed schema. */
SQLIO_API const char* sqlio_column_decltype(sqlio_stmt* stmt, int column);
SQLIO_API const char* sqlio_column_name(sqlio_stmt* stmt, int column);
SQLIO_API int sqlio_column_type(sqlio_stmt* stmt, int column);
SQLIO_API sqlio_int64 sqlio_column_int64(sqlio_stmt* stmt, int column);
SQLIO_API double sqlio_column_double(sqlio_stmt* stmt, int column);
SQLIO_API const unsigned char* sqlio_column_text(sqlio_stmt* stmt, int column);
SQLIO_API const void* sqlio_column_blob(sqlio_stmt* stmt, int column);
SQLIO_API int sqlio_column_bytes(sqlio_stmt* stmt, int column);

/* Connection state. schema and name: NULL or "main" (else -1). */
SQLIO_API sqlio_int64 sqlio_changes64(sqlio_db* db);
SQLIO_API sqlio_int64 sqlio_total_changes64(sqlio_db* db);
SQLIO_API sqlio_int64 sqlio_last_insert_rowid(sqlio_db* db);
SQLIO_API int sqlio_get_autocommit(sqlio_db* db);
SQLIO_API int sqlio_txn_state(sqlio_db* db, const char* schema);
SQLIO_API int sqlio_db_readonly(sqlio_db* db, const char* name);
SQLIO_API int sqlio_busy_timeout(sqlio_db* db, int milliseconds);
SQLIO_API int sqlio_limit(sqlio_db* db, int id, int new_value);
SQLIO_API int sqlio_extended_result_codes(sqlio_db* db, int on);
SQLIO_API void sqlio_interrupt(sqlio_db* db);
SQLIO_API int sqlio_is_interrupted(sqlio_db* db);

/* Errors of the connection's last call that failed (errmsg: valid until
** the next call on the connection). */
SQLIO_API int sqlio_errcode(sqlio_db* db);
SQLIO_API int sqlio_extended_errcode(sqlio_db* db);
SQLIO_API const char* sqlio_errmsg(sqlio_db* db);
SQLIO_API const char* sqlio_errstr(int code);

/* 1 if `sql` (NUL-terminated) ends with a complete statement, as
** sqlite3_complete answers (a semicolon outside strings and comments; after
** CREATE TRIGGER, the one after END), else 0; NULL gives 0. */
SQLIO_API int sqlio_complete(const char* sql);

/* sqlio's own version (not the SQLite version it follows, 3.55.0). */
SQLIO_API const char* sqlio_libversion(void);
SQLIO_API int sqlio_libversion_number(void);
SQLIO_API const char* sqlio_sourceid(void);

/* Application-defined functions (M6-2; sqlite3_create_function_v2).
** A function is registered on one connection under a name (ASCII
** case-insensitive, at most 255 bytes) and an argument count (-1: any,
** else 0 to 1000); a call of the name uses the one registered with that
** count, else the one registered with -1, before any built-in function.
** Give xFunc for a scalar function, or xStep and xFinal for an aggregate
** (registered, evaluated from M6-8b), or none of them to remove the
** function. eTextRep is SQLIO_UTF8 (SQLite's UTF-16 encodings are taken as
** UTF-8, as sqlio has no UTF-16), with these flags:
**   SQLIO_DETERMINISTIC: the same result for the same arguments; such a
**     function counts as constant (a WHERE term calling one is evaluated
**     once, before the scan) and does not stop an autocommit statement
**     from being retried after a conflict (ADR-0008); any other function
**     is called for each row;
**   SQLIO_INNOCUOUS: does not stop the retry either (ADR-0008);
**   SQLIO_DIRECTONLY: accepted (sqlio has no schema that calls functions).
** Replacing or removing the function a call of that name and count would
** use now, a built-in one included, while a statement of the connection is
** running (returned a row, not reset) is SQLIO_BUSY; otherwise statements
** use the new definition from their next run. Removing a function (or a
** built-in one) leaves an entry that hides any built-in of that name and
** count on the connection, as in SQLite. xDestroy(pApp) is called once no
** statement uses the definition any more after it is replaced or removed,
** when the connection closes, and when the call fails (a removal's own
** pApp at once). A function may not use its own connection: any call on
** it from inside the function is SQLIO_MISUSE (SQLite allows it).
** A function's error (sqlio_result_error) fails the statement with
** SQLIO_ERROR and the fixed text "user-defined function raised exception"
** (NFR-SEC-03: sqlio's messages are fixed texts). */
typedef struct sqlio_context sqlio_context;
typedef struct sqlio_value sqlio_value;
#define SQLIO_UTF8 1
#define SQLIO_UTF16LE 2
#define SQLIO_UTF16BE 3
#define SQLIO_UTF16 4
#define SQLIO_ANY 5
#define SQLIO_DETERMINISTIC 0x000000800
#define SQLIO_DIRECTONLY 0x000080000
#define SQLIO_INNOCUOUS 0x000200000

SQLIO_API int sqlio_create_function_v2(sqlio_db* db, const char* name, int nArg, int eTextRep, void* pApp,
                                       void (*xFunc)(sqlio_context*, int, sqlio_value**),
                                       void (*xStep)(sqlio_context*, int, sqlio_value**),
                                       void (*xFinal)(sqlio_context*), void (*xDestroy)(void*));

/* Inside a function: its pApp, and its arguments (valid until it returns),
** read as sqlite3_value_* reads them. */
SQLIO_API void* sqlio_user_data(sqlio_context* context);
SQLIO_API int sqlio_value_type(sqlio_value* value);
SQLIO_API sqlio_int64 sqlio_value_int64(sqlio_value* value);
SQLIO_API double sqlio_value_double(sqlio_value* value);
SQLIO_API const unsigned char* sqlio_value_text(sqlio_value* value);
SQLIO_API const void* sqlio_value_blob(sqlio_value* value);
SQLIO_API int sqlio_value_bytes(sqlio_value* value);

/* A function's result (NULL if it sets none); text and blob as bind_text
** and bind_blob take them (n < 0: text up to its NUL). An error result
** fails the statement: sqlio_result_error with SQLIO_ERROR,
** sqlio_result_error_toobig with SQLIO_TOOBIG, sqlio_result_error_nomem
** with SQLIO_NOMEM. */
SQLIO_API void sqlio_result_null(sqlio_context* context);
SQLIO_API void sqlio_result_int64(sqlio_context* context, sqlio_int64 value);
SQLIO_API void sqlio_result_double(sqlio_context* context, double value);
SQLIO_API void sqlio_result_text(sqlio_context* context, const char* value, int n, sqlio_destructor_type destructor);
SQLIO_API void sqlio_result_blob(sqlio_context* context, const void* value, int n, sqlio_destructor_type destructor);
SQLIO_API void sqlio_result_error(sqlio_context* context, const char* message, int n);
SQLIO_API void sqlio_result_error_toobig(sqlio_context* context);
SQLIO_API void sqlio_result_error_nomem(sqlio_context* context);

/* Frees memory sqlio gave to the caller (none of the functions above
** does yet). NULL is ignored. */
SQLIO_API void sqlio_free(void* memory);

#ifdef __cplusplus
}
#endif

#endif /* SQLIO_SQLIO_H */
