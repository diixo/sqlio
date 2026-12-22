/*
** The C ABI from C (ADR-0010 "Verification"; roadmap M4-10): this file is
** compiled as C99 against include/sqlite_mt/sqlite_mt.h and linked with
** the shared library, and it calls every function of the header once at
** least. argv[1] is a directory for the database file. Exit status 0 on
** success; each failed check prints its line.
*/
#include "sqlite_mt/sqlite_mt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(condition)                                         \
  do {                                                           \
    if (!(condition)) {                                          \
      fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #condition); \
      ++failures;                                                \
    }                                                            \
  } while (0)

static int destructor_calls = 0;
static void count_destructor(void* p) {
  (void)p;
  ++destructor_calls;
}

static int run(sqlite_mt_db* db, const char* sql) {
  sqlite_mt_stmt* stmt = NULL;
  int rc = sqlite_mt_prepare_v2(db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_MT_OK) return rc;
  rc = sqlite_mt_step(stmt);
  sqlite_mt_finalize(stmt);
  return rc;
}

int main(int argc, char** argv) {
  char path[4096];
  sqlite_mt_db* db = NULL;
  sqlite_mt_db* other = NULL;
  sqlite_mt_stmt* stmt = NULL;
  const char* tail = NULL;
  static char text[] = "hello";

  if (argc < 2 || strlen(argv[1]) > sizeof(path) - 16) {
    fprintf(stderr, "usage: c_api_test <directory>\n");
    return 2;
  }
  snprintf(path, sizeof(path), "%s/c_api.db", argv[1]);
  remove(path);

  /* Versions and texts. */
  CHECK(sqlite_mt_libversion() != NULL && sqlite_mt_libversion()[0] != '\0');
  CHECK(sqlite_mt_libversion_number() >= 0);
  CHECK(sqlite_mt_sourceid() != NULL && strncmp(sqlite_mt_sourceid(), "sqlite-mt", 9) == 0);
  CHECK(strcmp(sqlite_mt_errstr(SQLITE_MT_BUSY), "database is locked") == 0);

  /* Open, create a table, write. */
  CHECK(sqlite_mt_open_v2(path, &db, SQLITE_MT_OPEN_READWRITE | SQLITE_MT_OPEN_CREATE, NULL) == SQLITE_MT_OK);
  CHECK(db != NULL);
  CHECK(sqlite_mt_busy_timeout(db, 1000) == SQLITE_MT_OK);
  CHECK(sqlite_mt_extended_result_codes(db, 0) == SQLITE_MT_OK);
  CHECK(sqlite_mt_limit(db, SQLITE_MT_LIMIT_VARIABLE_NUMBER, -1) == 32766);
  CHECK(sqlite_mt_db_readonly(db, "main") == 0);
  CHECK(sqlite_mt_get_autocommit(db) == 1);
  CHECK(sqlite_mt_txn_state(db, NULL) == SQLITE_MT_TXN_NONE);
  CHECK(run(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, v, w)") == SQLITE_MT_DONE);

  CHECK(sqlite_mt_prepare_v2(db, "INSERT INTO t(v, w) VALUES (?, ?); SELECT 1", -1, &stmt, &tail) == SQLITE_MT_OK);
  CHECK(stmt != NULL && tail != NULL && strcmp(tail, " SELECT 1") == 0);
  CHECK(sqlite_mt_stmt_readonly(stmt) == 0);
  CHECK(sqlite_mt_bind_parameter_count(stmt) == 2);
  CHECK(sqlite_mt_bind_text(stmt, 1, text, -1, count_destructor) == SQLITE_MT_OK);
  CHECK(destructor_calls == 1);
  CHECK(sqlite_mt_bind_blob(stmt, 2, "\x01\x02", 2, SQLITE_MT_TRANSIENT) == SQLITE_MT_OK);
  CHECK(sqlite_mt_bind_int64(stmt, 3, 1) == SQLITE_MT_RANGE);
  CHECK(sqlite_mt_step(stmt) == SQLITE_MT_DONE);
  CHECK(sqlite_mt_changes64(db) == 1);
  CHECK(sqlite_mt_total_changes64(db) == 1);
  CHECK(sqlite_mt_last_insert_rowid(db) == 1);
  CHECK(sqlite_mt_reset(stmt) == SQLITE_MT_OK);
  CHECK(sqlite_mt_clear_bindings(stmt) == SQLITE_MT_OK);
  CHECK(sqlite_mt_bind_double(stmt, 1, 2.5) == SQLITE_MT_OK);
  CHECK(sqlite_mt_bind_null(stmt, 2) == SQLITE_MT_OK);
  CHECK(sqlite_mt_step(stmt) == SQLITE_MT_DONE);
  CHECK(sqlite_mt_finalize(stmt) == SQLITE_MT_OK);

  /* A second connection to the same file sees the rows. */
  CHECK(sqlite_mt_open_v2(path, &other, SQLITE_MT_OPEN_READONLY, NULL) == SQLITE_MT_OK);
  CHECK(sqlite_mt_db_readonly(other, NULL) == 1);
  CHECK(sqlite_mt_prepare_v2(other, "SELECT id, v, w FROM t ORDER BY id", -1, &stmt, NULL) == SQLITE_MT_OK);
  CHECK(sqlite_mt_stmt_readonly(stmt) == 1);
  CHECK(sqlite_mt_column_count(stmt) == 3);
  CHECK(strcmp(sqlite_mt_column_name(stmt, 1), "v") == 0);
  CHECK(sqlite_mt_step(stmt) == SQLITE_MT_ROW);
  CHECK(sqlite_mt_column_type(stmt, 0) == SQLITE_MT_INTEGER);
  CHECK(sqlite_mt_column_int64(stmt, 0) == 1);
  CHECK(strcmp((const char*)sqlite_mt_column_text(stmt, 1), "hello") == 0);
  CHECK(sqlite_mt_column_bytes(stmt, 2) == 2);
  CHECK(memcmp(sqlite_mt_column_blob(stmt, 2), "\x01\x02", 2) == 0);
  CHECK(sqlite_mt_step(stmt) == SQLITE_MT_ROW);
  CHECK(sqlite_mt_column_double(stmt, 1) == 2.5);
  CHECK(sqlite_mt_column_type(stmt, 2) == SQLITE_MT_NULL);
  CHECK(sqlite_mt_step(stmt) == SQLITE_MT_DONE);
  CHECK(sqlite_mt_finalize(stmt) == SQLITE_MT_OK);
  CHECK(run(other, "DELETE FROM t") == SQLITE_MT_READONLY);
  CHECK(sqlite_mt_errcode(other) == SQLITE_MT_READONLY);
  CHECK(sqlite_mt_extended_errcode(other) == SQLITE_MT_READONLY);
  CHECK(strcmp(sqlite_mt_errmsg(other), "attempt to write a readonly database") == 0);
  CHECK(sqlite_mt_close(other) == SQLITE_MT_OK);

  /* Errors and the extended codes. */
  CHECK(run(db, "INSERT INTO t(id) VALUES (1)") == SQLITE_MT_CONSTRAINT);
  CHECK(sqlite_mt_extended_errcode(db) == SQLITE_MT_CONSTRAINT_PRIMARYKEY);
  CHECK(sqlite_mt_extended_result_codes(db, 1) == SQLITE_MT_OK);
  CHECK(run(db, "INSERT INTO t(id) VALUES (1)") == SQLITE_MT_CONSTRAINT_PRIMARYKEY);

  /* A transaction, an interrupt flag, and close_v2 with a statement alive. */
  CHECK(run(db, "BEGIN") == SQLITE_MT_DONE);
  CHECK(sqlite_mt_get_autocommit(db) == 0);
  CHECK(sqlite_mt_txn_state(db, "main") == SQLITE_MT_TXN_READ);
  CHECK(run(db, "COMMIT") == SQLITE_MT_DONE);
  sqlite_mt_interrupt(db);
  CHECK(sqlite_mt_is_interrupted(db) == 1);
  CHECK(sqlite_mt_prepare_v2(db, "SELECT id FROM t ORDER BY id DESC", -1, &stmt, NULL) == SQLITE_MT_OK);
  CHECK(sqlite_mt_step(stmt) == SQLITE_MT_ROW);
  CHECK(sqlite_mt_is_interrupted(db) == 0);
  CHECK(sqlite_mt_close(db) == SQLITE_MT_BUSY);
  CHECK(sqlite_mt_close_v2(db) == SQLITE_MT_OK);
  CHECK(sqlite_mt_column_int64(stmt, 0) == 2);
  CHECK(sqlite_mt_finalize(stmt) == SQLITE_MT_OK); /* closes the connection */

  sqlite_mt_free(NULL); /* nothing the library returned needs freeing yet */
  remove(path);
  if (failures != 0) {
    fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  return 0;
}
