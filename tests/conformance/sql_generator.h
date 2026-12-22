#ifndef SQLITE_MT_TESTS_CONFORMANCE_SQL_GENERATOR_H
#define SQLITE_MT_TESTS_CONFORMANCE_SQL_GENERATOR_H

// A grammar-based random SQL generator over sqlite-mt's M4 subset
// (docs/sql/spec.md; roadmap M4-11a), for the SQL differential harness.
// The same seed gives the same statements on every platform (only
// std::mt19937_64 and its raw output are used).
//
// It writes CREATE TABLE (with and without an INTEGER PRIMARY KEY, columns
// of assorted declared types), INSERT (several rows, INSERT ... SELECT), UPDATE (moving rows by their key too), DELETE,
// SELECT (expressions, WHERE, ORDER BY, LIMIT and OFFSET in both forms,
// sqlite_schema, table names in any quotes), BEGIN [DEFERRED | IMMEDIATE |
// EXCLUSIVE], COMMIT, END, ROLLBACK and DROP TABLE [IF EXISTS]. Literals
// include hexadecimal integers. Expressions use every operator and function of
// the subset with values chosen to reach the edges: integer overflow,
// NULLs, text that looks like numbers, blobs, collations.
//
// Rows always get their rowid explicitly (never NULL), because the
// engines allocate rowids differently by design (spec §9). Statements may
// fail; the harness compares failures too.

#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace conformance {

class SqlGenerator {
 public:
  explicit SqlGenerator(std::uint64_t seed);

  // The CREATE TABLE statements to start a workload with.
  std::vector<std::string> schema();
  // One random statement.
  std::string statement();
  // One random SELECT, INSERT, UPDATE or DELETE (the statements of a
  // transaction in a SQL history, M4-12), in statement()'s proportions.
  std::string dml();
  // DROP and CREATE of one of the tables (two statements in one text), or
  // CREATE TABLE IF NOT EXISTS: the DDL statement() gives.
  std::string ddl();

 private:
  struct Table {
    std::string name;
    bool has_key = true;     // an INTEGER PRIMARY KEY named id
    std::vector<std::string> columns;  // besides id
  };

  unsigned below(unsigned n);
  bool chance(unsigned percent);
  const std::string& pick(const std::vector<std::string>& options);

  std::string create(Table& table);
  const Table& table();
  std::string key_name(const Table& t);
  std::string literal();
  std::string quoted(const std::string& name);
  std::string key_value();
  std::string column(const Table* t);
  std::string expression(const Table* t, int depth);
  std::string condition(const Table* t, int depth);
  std::string select();
  std::string order_by(const Table* t, unsigned results, const std::vector<std::string>& aliases);
  std::string insert();
  std::string update();
  std::string remove();

  std::mt19937_64 rng_;
  std::vector<Table> tables_;
  int created_ = 0;
};

}  // namespace conformance
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_CONFORMANCE_SQL_GENERATOR_H
