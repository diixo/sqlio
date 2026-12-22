/*
** sqlite-mt C API (FR-API-01, ADR-0010, ADR-0008).
**
** The functions take SQLite's names after the sqlite_mt_ prefix and behave
** as their SQLite 3.55.0 namesakes, except where this header says
** otherwise; the result codes have SQLite's numeric values. Valid C99 and
** C++17. All text is UTF-8.
**
** Differences from SQLite (see also docs/sql/spec.md section 9):
** - Concurrent writers: connections to one file in one process share one
**   engine, and their transactions run at the same time (MVCC). A plain
**   BEGIN transaction whose COMMIT conflicts with another transaction's
**   gets SQLITE_MT_BUSY_SNAPSHOT and is rolled back; BEGIN IMMEDIATE and
**   BEGIN EXCLUSIVE take the exclusive-writer token and never conflict.
**   An autocommit statement that conflicts is run again, up to 10 times
**   within the busy timeout (5000 ms by default, where SQLite's is 0),
**   then fails with SQLITE_MT_BUSY_SNAPSHOT; it never fails having
**   changed anything.
** - sqlite_mt_txn_state reports SQLITE_MT_TXN_READ from BEGIN on (the
**   snapshot is taken then) and SQLITE_MT_TXN_WRITE from BEGIN IMMEDIATE.
** - A connection is used by one thread at a time: a call that enters
**   while another thread is inside a call on the same connection (or one
**   of its statements) returns SQLITE_MT_MISUSE and changes nothing.
**   sqlite_mt_interrupt may be called from any thread.
** - Connections to one file share its engine: a connection opened
**   read-only shares an engine open for writing (the connection stays
**   read-only); a connection opened for writing while the file's engine
**   is open read-only in this process fails with SQLITE_MT_BUSY.
** - ":memory:", "" and SQLITE_MT_OPEN_MEMORY open a private in-memory
**   database (at most 1 GiB). Named shared in-memory databases
**   ("cache=shared") are refused with SQLITE_MT_ERROR.
** - Error messages are fixed texts; they never contain SQL text, values,
**   names or paths.
** - A file that cannot be opened for writing is SQLITE_MT_CANTOPEN; SQLite
**   would open it read-only instead.
** - Functions that return a value (column_*, changes64, txn_state, ...)
**   give 0, NULL or -1 while another thread is inside a call on the
**   connection; errcode, extended_errcode and errmsg always answer.
**
** Result codes. The functions and sqlite_mt_errcode give the primary code
** (SQLITE_MT_BUSY) unless the connection was opened with
** SQLITE_MT_OPEN_EXRESCODE or sqlite_mt_extended_result_codes(db, 1) was
** called; sqlite_mt_extended_errcode always gives the extended code. The
** extended codes sqlite-mt reports:
** - SQLITE_MT_BUSY_SNAPSHOT: a commit conflicted (CONFLICT);
**   SQLITE_MT_BUSY: a wait timed out (BUSY_TIMEOUT);
** - SQLITE_MT_ABORT: the snapshot expired (SNAPSHOT_TOO_OLD);
**   SQLITE_MT_ABORT_ROLLBACK: a SELECT's transaction was rolled back;
** - SQLITE_MT_IOERR: an I/O error with a known outcome (nothing was
**   committed); SQLITE_MT_IOERR_FSYNC: a COMMIT whose outcome is unknown:
**   it was written but not made durable, so it may or may not survive a
**   crash (COMMIT_OUTCOME_UNKNOWN);
** - SQLITE_MT_CONSTRAINT_PRIMARYKEY, SQLITE_MT_CONSTRAINT_ROWID;
** - SQLITE_MT_READONLY: a write on a read-only connection or on a file
**   sqlite-mt cannot write;
** - SQLITE_MT_TOOBIG, SQLITE_MT_RANGE, SQLITE_MT_MISMATCH, SQLITE_MT_FULL,
**   SQLITE_MT_CORRUPT, SQLITE_MT_NOTADB, SQLITE_MT_CANTOPEN,
**   SQLITE_MT_INTERRUPT, SQLITE_MT_NOMEM, SQLITE_MT_MISUSE, SQLITE_MT_PERM
**   (a URI asking for more access than the flags allow), SQLITE_MT_ERROR
**   (SQL errors, and features outside sqlite-mt's subset).
*/
#ifndef SQLITE_MT_SQLITE_MT_H
#define SQLITE_MT_SQLITE_MT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#if defined(SQLITE_MT_C_EXPORTS)
#define SQLITE_MT_API __declspec(dllexport)
#else
#define SQLITE_MT_API
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define SQLITE_MT_API __attribute__((visibility("default")))
#else
#define SQLITE_MT_API
#endif

typedef struct sqlite_mt_db sqlite_mt_db;
typedef struct sqlite_mt_stmt sqlite_mt_stmt;
typedef int64_t sqlite_mt_int64;
typedef void (*sqlite_mt_destructor_type)(void*);

/* bind_text and bind_blob: the caller keeps the value alive until the
** statement is finalized or rebound (STATIC), sqlite-mt copies it
** (TRANSIENT), or the function given is called once sqlite-mt no longer
** needs it (sqlite-mt copies the value and calls it before returning). */
#define SQLITE_MT_STATIC ((sqlite_mt_destructor_type)0)
#define SQLITE_MT_TRANSIENT ((sqlite_mt_destructor_type)-1)

/* Primary result codes (SQLite's values). */
#define SQLITE_MT_OK 0
#define SQLITE_MT_ERROR 1
#define SQLITE_MT_INTERNAL 2
#define SQLITE_MT_PERM 3
#define SQLITE_MT_ABORT 4
#define SQLITE_MT_BUSY 5
#define SQLITE_MT_LOCKED 6
#define SQLITE_MT_NOMEM 7
#define SQLITE_MT_READONLY 8
#define SQLITE_MT_INTERRUPT 9
#define SQLITE_MT_IOERR 10
#define SQLITE_MT_CORRUPT 11
#define SQLITE_MT_NOTFOUND 12
#define SQLITE_MT_FULL 13
#define SQLITE_MT_CANTOPEN 14
#define SQLITE_MT_PROTOCOL 15
#define SQLITE_MT_EMPTY 16
#define SQLITE_MT_SCHEMA 17
#define SQLITE_MT_TOOBIG 18
#define SQLITE_MT_CONSTRAINT 19
#define SQLITE_MT_MISMATCH 20
#define SQLITE_MT_MISUSE 21
#define SQLITE_MT_NOLFS 22
#define SQLITE_MT_AUTH 23
#define SQLITE_MT_FORMAT 24
#define SQLITE_MT_RANGE 25
#define SQLITE_MT_NOTADB 26
#define SQLITE_MT_NOTICE 27
#define SQLITE_MT_WARNING 28
#define SQLITE_MT_ROW 100
#define SQLITE_MT_DONE 101

/* The extended result codes sqlite-mt reports (SQLite's values). */
#define SQLITE_MT_ABORT_ROLLBACK (SQLITE_MT_ABORT | (2 << 8))
#define SQLITE_MT_BUSY_SNAPSHOT (SQLITE_MT_BUSY | (2 << 8))
#define SQLITE_MT_IOERR_FSYNC (SQLITE_MT_IOERR | (4 << 8))
#define SQLITE_MT_CONSTRAINT_PRIMARYKEY (SQLITE_MT_CONSTRAINT | (6 << 8))
#define SQLITE_MT_CONSTRAINT_ROWID (SQLITE_MT_CONSTRAINT | (10 << 8))

/* sqlite_mt_open_v2 flags: READONLY, READWRITE or READWRITE | CREATE, with
** any of the others. URI takes "file:" names as URIs (mode=ro, rw, rwc
** and memory; vfs must be absent; cache=private; other parameters are
** ignored). NOMUTEX and PRIVATECACHE are what sqlite-mt does anyway; any
** other flag is SQLITE_MT_MISUSE. */
#define SQLITE_MT_OPEN_READONLY 0x00000001
#define SQLITE_MT_OPEN_READWRITE 0x00000002
#define SQLITE_MT_OPEN_CREATE 0x00000004
#define SQLITE_MT_OPEN_URI 0x00000040
#define SQLITE_MT_OPEN_MEMORY 0x00000080
#define SQLITE_MT_OPEN_NOMUTEX 0x00008000
#define SQLITE_MT_OPEN_PRIVATECACHE 0x00040000
#define SQLITE_MT_OPEN_EXRESCODE 0x02000000

/* Column types. */
#define SQLITE_MT_INTEGER 1
#define SQLITE_MT_FLOAT 2
#define SQLITE_MT_TEXT 3
#define SQLITE_MT_BLOB 4
#define SQLITE_MT_NULL 5

/* sqlite_mt_txn_state. */
#define SQLITE_MT_TXN_NONE 0
#define SQLITE_MT_TXN_READ 1
#define SQLITE_MT_TXN_WRITE 2

/* sqlite_mt_limit categories (SQLite's). LENGTH bounds bound values;
** SQL_LENGTH, COLUMN, EXPR_DEPTH, FUNCTION_ARG and VARIABLE_NUMBER bound
** texts prepared afterwards; the others are kept and reported but have
** nothing to bound in sqlite-mt yet. */
#define SQLITE_MT_LIMIT_LENGTH 0
#define SQLITE_MT_LIMIT_SQL_LENGTH 1
#define SQLITE_MT_LIMIT_COLUMN 2
#define SQLITE_MT_LIMIT_EXPR_DEPTH 3
#define SQLITE_MT_LIMIT_COMPOUND_SELECT 4
#define SQLITE_MT_LIMIT_VDBE_OP 5
#define SQLITE_MT_LIMIT_FUNCTION_ARG 6
#define SQLITE_MT_LIMIT_ATTACHED 7
#define SQLITE_MT_LIMIT_LIKE_PATTERN_LENGTH 8
#define SQLITE_MT_LIMIT_VARIABLE_NUMBER 9
#define SQLITE_MT_LIMIT_TRIGGER_DEPTH 10
#define SQLITE_MT_LIMIT_WORKER_THREADS 11
#define SQLITE_MT_LIMIT_PARSER_DEPTH 12
#define SQLITE_MT_LIMIT_SCHEMA 13
#define SQLITE_MT_LIMIT_TRIGGER_STEPS 14
#define SQLITE_MT_LIMIT_CTES 15

/* Connections. vfs must be NULL. As in SQLite, *db is set even when the
** open fails (except for SQLITE_MT_NOMEM, or db == NULL): its errcode and
** errmsg say why, and it must be closed. */
SQLITE_MT_API int sqlite_mt_open_v2(const char* filename, sqlite_mt_db** db, int flags, const char* vfs);
/* SQLITE_MT_BUSY while statements of the connection are not finalized. */
SQLITE_MT_API int sqlite_mt_close(sqlite_mt_db* db);
/* Closes once the last statement of the connection is finalized. */
SQLITE_MT_API int sqlite_mt_close_v2(sqlite_mt_db* db);

/* Statements. nbyte < 0 reads up to the NUL; *tail (if given) points after
** the statement. An empty text gives *stmt == NULL and SQLITE_MT_OK. */
SQLITE_MT_API int sqlite_mt_prepare_v2(sqlite_mt_db* db, const char* sql, int nbyte, sqlite_mt_stmt** stmt,
                                       const char** tail);
SQLITE_MT_API int sqlite_mt_step(sqlite_mt_stmt* stmt);
SQLITE_MT_API int sqlite_mt_reset(sqlite_mt_stmt* stmt);
SQLITE_MT_API int sqlite_mt_finalize(sqlite_mt_stmt* stmt);
SQLITE_MT_API int sqlite_mt_stmt_readonly(sqlite_mt_stmt* stmt);

/* Parameters, from 1. */
SQLITE_MT_API int sqlite_mt_bind_null(sqlite_mt_stmt* stmt, int index);
SQLITE_MT_API int sqlite_mt_bind_int64(sqlite_mt_stmt* stmt, int index, sqlite_mt_int64 value);
SQLITE_MT_API int sqlite_mt_bind_double(sqlite_mt_stmt* stmt, int index, double value);
/* n < 0: up to the NUL. */
SQLITE_MT_API int sqlite_mt_bind_text(sqlite_mt_stmt* stmt, int index, const char* value, int n,
                                      sqlite_mt_destructor_type destructor);
/* n must not be negative. */
SQLITE_MT_API int sqlite_mt_bind_blob(sqlite_mt_stmt* stmt, int index, const void* value, int n,
                                      sqlite_mt_destructor_type destructor);
SQLITE_MT_API int sqlite_mt_bind_parameter_count(sqlite_mt_stmt* stmt);
SQLITE_MT_API int sqlite_mt_clear_bindings(sqlite_mt_stmt* stmt);

/* Result columns, from 0. Pointers stay valid until the next step, reset
** or finalize of the statement, or a conversion of the same column. */
SQLITE_MT_API int sqlite_mt_column_count(sqlite_mt_stmt* stmt);
SQLITE_MT_API const char* sqlite_mt_column_name(sqlite_mt_stmt* stmt, int column);
SQLITE_MT_API int sqlite_mt_column_type(sqlite_mt_stmt* stmt, int column);
SQLITE_MT_API sqlite_mt_int64 sqlite_mt_column_int64(sqlite_mt_stmt* stmt, int column);
SQLITE_MT_API double sqlite_mt_column_double(sqlite_mt_stmt* stmt, int column);
SQLITE_MT_API const unsigned char* sqlite_mt_column_text(sqlite_mt_stmt* stmt, int column);
SQLITE_MT_API const void* sqlite_mt_column_blob(sqlite_mt_stmt* stmt, int column);
SQLITE_MT_API int sqlite_mt_column_bytes(sqlite_mt_stmt* stmt, int column);

/* Connection state. schema and name: NULL or "main" (else -1). */
SQLITE_MT_API sqlite_mt_int64 sqlite_mt_changes64(sqlite_mt_db* db);
SQLITE_MT_API sqlite_mt_int64 sqlite_mt_total_changes64(sqlite_mt_db* db);
SQLITE_MT_API sqlite_mt_int64 sqlite_mt_last_insert_rowid(sqlite_mt_db* db);
SQLITE_MT_API int sqlite_mt_get_autocommit(sqlite_mt_db* db);
SQLITE_MT_API int sqlite_mt_txn_state(sqlite_mt_db* db, const char* schema);
SQLITE_MT_API int sqlite_mt_db_readonly(sqlite_mt_db* db, const char* name);
SQLITE_MT_API int sqlite_mt_busy_timeout(sqlite_mt_db* db, int milliseconds);
SQLITE_MT_API int sqlite_mt_limit(sqlite_mt_db* db, int id, int new_value);
SQLITE_MT_API int sqlite_mt_extended_result_codes(sqlite_mt_db* db, int on);
SQLITE_MT_API void sqlite_mt_interrupt(sqlite_mt_db* db);
SQLITE_MT_API int sqlite_mt_is_interrupted(sqlite_mt_db* db);

/* Errors of the connection's last call that failed (errmsg: valid until
** the next call on the connection). */
SQLITE_MT_API int sqlite_mt_errcode(sqlite_mt_db* db);
SQLITE_MT_API int sqlite_mt_extended_errcode(sqlite_mt_db* db);
SQLITE_MT_API const char* sqlite_mt_errmsg(sqlite_mt_db* db);
SQLITE_MT_API const char* sqlite_mt_errstr(int code);

/* sqlite-mt's own version (not the SQLite version it follows, 3.55.0). */
SQLITE_MT_API const char* sqlite_mt_libversion(void);
SQLITE_MT_API int sqlite_mt_libversion_number(void);
SQLITE_MT_API const char* sqlite_mt_sourceid(void);

/* Frees memory sqlite-mt gave to the caller (none of the functions above
** does yet). NULL is ignored. */
SQLITE_MT_API void sqlite_mt_free(void* memory);

#ifdef __cplusplus
}
#endif

#endif /* SQLITE_MT_SQLITE_MT_H */
