/*
** The C ABI from C (ADR-0010 "Verification"; roadmap M4-10): this file is
** compiled as C99 against include/sqlio/sqlio.h and linked with
** the shared library, and it calls every function of the header once at
** least. argv[1] is a directory for the database file. Exit status 0 on
** success; each failed check prints its line.
*/
#include "sqlio/sqlio.h"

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

static int run(sqlio_db* db, const char* sql) {
  sqlio_stmt* stmt = NULL;
  int rc = sqlio_prepare_v2(db, sql, -1, &stmt, NULL);
  if (rc != SQLIO_OK) return rc;
  rc = sqlio_step(stmt);
  sqlio_finalize(stmt);
  return rc;
}

int main(int argc, char** argv) {
  char path[4096];
  sqlio_db* db = NULL;
  sqlio_db* other = NULL;
  sqlio_stmt* stmt = NULL;
  const char* tail = NULL;
  static char text[] = "hello";

  if (argc < 2 || strlen(argv[1]) > sizeof(path) - 16) {
    fprintf(stderr, "usage: c_api_test <directory>\n");
    return 2;
  }
  snprintf(path, sizeof(path), "%s/c_api.db", argv[1]);
  remove(path);

  /* Versions and texts. */
  CHECK(sqlio_libversion() != NULL && sqlio_libversion()[0] != '\0');
  CHECK(sqlio_libversion_number() >= 0);
  CHECK(sqlio_sourceid() != NULL && strncmp(sqlio_sourceid(), "sqlio", 5) == 0);
  CHECK(strcmp(sqlio_errstr(SQLIO_BUSY), "database is locked") == 0);

  /* Open, create a table, write. */
  CHECK(sqlio_open_v2(path, &db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, NULL) == SQLIO_OK);
  CHECK(db != NULL);
  CHECK(sqlio_busy_timeout(db, 1000) == SQLIO_OK);
  CHECK(sqlio_extended_result_codes(db, 0) == SQLIO_OK);
  CHECK(sqlio_limit(db, SQLIO_LIMIT_VARIABLE_NUMBER, -1) == 32766);
  CHECK(sqlio_db_readonly(db, "main") == 0);
  CHECK(sqlio_get_autocommit(db) == 1);
  CHECK(sqlio_txn_state(db, NULL) == SQLIO_TXN_NONE);
  CHECK(run(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, v, w)") == SQLIO_DONE);

  CHECK(sqlio_prepare_v2(db, "INSERT INTO t(v, w) VALUES (?, ?); SELECT 1", -1, &stmt, &tail) == SQLIO_OK);
  CHECK(stmt != NULL && tail != NULL && strcmp(tail, " SELECT 1") == 0);
  CHECK(sqlio_stmt_readonly(stmt) == 0);
  CHECK(sqlio_bind_parameter_count(stmt) == 2);
  CHECK(sqlio_bind_parameter_name(stmt, 1) == NULL);
  CHECK(sqlio_bind_parameter_index(stmt, ":v") == 0);
  CHECK(sqlio_complete("SELECT 1;") == 1 && sqlio_complete("SELECT 1") == 0);
  CHECK(sqlio_bind_text(stmt, 1, text, -1, count_destructor) == SQLIO_OK);
  CHECK(destructor_calls == 1);
  CHECK(sqlio_bind_blob(stmt, 2, "\x01\x02", 2, SQLIO_TRANSIENT) == SQLIO_OK);
  CHECK(sqlio_bind_int64(stmt, 3, 1) == SQLIO_RANGE);
  CHECK(sqlio_step(stmt) == SQLIO_DONE);
  CHECK(sqlio_changes64(db) == 1);
  CHECK(sqlio_total_changes64(db) == 1);
  CHECK(sqlio_last_insert_rowid(db) == 1);
  CHECK(sqlio_reset(stmt) == SQLIO_OK);
  CHECK(sqlio_clear_bindings(stmt) == SQLIO_OK);
  CHECK(sqlio_bind_double(stmt, 1, 2.5) == SQLIO_OK);
  CHECK(sqlio_bind_null(stmt, 2) == SQLIO_OK);
  CHECK(sqlio_step(stmt) == SQLIO_DONE);
  CHECK(sqlio_finalize(stmt) == SQLIO_OK);

  /* A second connection to the same file sees the rows. */
  CHECK(sqlio_open_v2(path, &other, SQLIO_OPEN_READONLY, NULL) == SQLIO_OK);
  CHECK(sqlio_db_readonly(other, NULL) == 1);
  CHECK(sqlio_prepare_v2(other, "SELECT id, v, w FROM t ORDER BY id", -1, &stmt, NULL) == SQLIO_OK);
  CHECK(sqlio_stmt_readonly(stmt) == 1);
  CHECK(sqlio_column_count(stmt) == 3);
  CHECK(strcmp(sqlio_column_name(stmt, 1), "v") == 0);
  CHECK(sqlio_step(stmt) == SQLIO_ROW);
  CHECK(sqlio_column_type(stmt, 0) == SQLIO_INTEGER);
  CHECK(sqlio_column_int64(stmt, 0) == 1);
  CHECK(strcmp((const char*)sqlio_column_text(stmt, 1), "hello") == 0);
  CHECK(sqlio_column_bytes(stmt, 2) == 2);
  CHECK(memcmp(sqlio_column_blob(stmt, 2), "\x01\x02", 2) == 0);
  CHECK(sqlio_step(stmt) == SQLIO_ROW);
  CHECK(sqlio_column_double(stmt, 1) == 2.5);
  CHECK(sqlio_column_type(stmt, 2) == SQLIO_NULL);
  CHECK(sqlio_step(stmt) == SQLIO_DONE);
  CHECK(sqlio_finalize(stmt) == SQLIO_OK);
  CHECK(run(other, "DELETE FROM t") == SQLIO_READONLY);
  CHECK(sqlio_errcode(other) == SQLIO_READONLY);
  CHECK(sqlio_extended_errcode(other) == SQLIO_READONLY);
  CHECK(strcmp(sqlio_errmsg(other), "attempt to write a readonly database") == 0);
  CHECK(sqlio_close(other) == SQLIO_OK);

  /* Errors and the extended codes. */
  CHECK(run(db, "INSERT INTO t(id) VALUES (1)") == SQLIO_CONSTRAINT);
  CHECK(sqlio_extended_errcode(db) == SQLIO_CONSTRAINT_PRIMARYKEY);
  CHECK(sqlio_extended_result_codes(db, 1) == SQLIO_OK);
  CHECK(run(db, "INSERT INTO t(id) VALUES (1)") == SQLIO_CONSTRAINT_PRIMARYKEY);

  /* A transaction, an interrupt flag, and close_v2 with a statement alive. */
  CHECK(run(db, "BEGIN") == SQLIO_DONE);
  CHECK(sqlio_get_autocommit(db) == 0);
  CHECK(sqlio_txn_state(db, "main") == SQLIO_TXN_READ);
  CHECK(run(db, "COMMIT") == SQLIO_DONE);
  sqlio_interrupt(db);
  CHECK(sqlio_is_interrupted(db) == 1);
  CHECK(sqlio_prepare_v2(db, "SELECT id FROM t ORDER BY id DESC", -1, &stmt, NULL) == SQLIO_OK);
  CHECK(sqlio_step(stmt) == SQLIO_ROW);
  CHECK(sqlio_is_interrupted(db) == 0);
  CHECK(sqlio_close(db) == SQLIO_BUSY);
  CHECK(sqlio_close_v2(db) == SQLIO_OK);
  CHECK(sqlio_column_int64(stmt, 0) == 2);
  CHECK(sqlio_finalize(stmt) == SQLIO_OK); /* closes the connection */

  sqlio_free(NULL); /* nothing the library returned needs freeing yet */
  remove(path);
  if (failures != 0) {
    fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  return 0;
}
