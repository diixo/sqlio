#include "conformance/slt_runner.h"

#include "api/session.h"
#include "conformance/digest.h"
#include "sql/lexer.h"
#include "sql/number.h"
#include "sql/parser.h"
#include "sql/value.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <utility>

namespace sqlite_mt {
namespace conformance {
namespace {

using sqlite_format::Value;

// sqllogictest.c's Script: nextLine, nextIsBlank, findStartOfNextRecord,
// tokenizeLine.
class Script {
 public:
  explicit Script(std::string_view text) : text_(text) {}

  // The next line that is not a comment: '\r' dropped, all spaces as empty.
  bool next_line() {
    for (;;) {
      if (next_ >= text_.size()) {
        cur_ = text_.size();
        line_.clear();
        return false;
      }
      cur_ = next_;
      ++number_;
      std::size_t end = text_.find('\n', cur_);
      if (end == std::string_view::npos) end = text_.size();
      next_ = end + 1;
      std::string_view line = text_.substr(cur_, end - cur_);
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
      line_ = std::string(line);
      if (std::all_of(line_.begin(), line_.end(), [](char c) { return std::isspace(static_cast<unsigned char>(c)); })) {
        line_.clear();
      }
      if (line_.empty() || line_[0] != '#') return true;
    }
  }

  bool next_is_blank() const {
    std::size_t i = next_;
    if (i >= text_.size()) return true;
    while (i < text_.size() && std::isspace(static_cast<unsigned char>(text_[i]))) {
      if (text_[i] == '\n') return true;
      ++i;
    }
    return false;
  }

  bool find_start_of_next_record() {
    if (cur_ > 0) {  // as the C code: not after a one-line record on line 1
      while (!line_.empty() && cur_ < text_.size()) next_line();
    } else {
      next_line();
    }
    while (line_.empty() && cur_ < text_.size()) next_line();
    return cur_ < text_.size();
  }

  // Up to four whitespace-separated tokens of the current line.
  std::vector<std::string> tokens() {
    start_ = number_;
    std::vector<std::string> out(4);
    std::size_t j = 0;
    for (std::size_t i = 0; i < out.size() && j < line_.size(); ++i) {
      while (j < line_.size() && std::isspace(static_cast<unsigned char>(line_[j]))) ++j;
      const std::size_t begin = j;
      while (j < line_.size() && !std::isspace(static_cast<unsigned char>(line_[j]))) ++j;
      out[i] = line_.substr(begin, j - begin);
      ++j;
    }
    return out;
  }

  const std::string& line() const { return line_; }
  int start_line() const { return start_; }

 private:
  std::string_view text_;
  std::size_t cur_ = 0;
  std::size_t next_ = 0;
  int number_ = 0;
  int start_ = 0;
  std::string line_;
};

bool same_name(const std::string& a, const char* b) {
  std::size_t i = 0;
  for (; i < a.size() && b[i] != '\0'; ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
  }
  return i == a.size() && b[i] == '\0';
}

// slt_sqlite.c's sqliteQuery, per column type.
std::string render(const Value& v, char type) {
  if (v.type == Value::Type::kNull) return "NULL";
  switch (type) {
    case 'T': {
      std::string text = sql::to_text(v);
      const std::size_t nul = text.find('\0');
      if (nul != std::string::npos) text.resize(nul);  // a C string
      if (text.empty()) return "(empty)";
      for (char& c : text) {
        if (static_cast<unsigned char>(c) < ' ' || static_cast<unsigned char>(c) > '~') c = '@';
      }
      return text;
    }
    case 'I': {
      // sqlite3_column_int: the low 32 bits of the INTEGER.
      const auto low = static_cast<std::uint32_t>(static_cast<std::uint64_t>(sql::to_int64(v)));
      const std::int64_t n = low <= 0x7fffffffu ? static_cast<std::int64_t>(low)
                                                : static_cast<std::int64_t>(low) - 0x100000000LL;
      return std::to_string(n);
    }
    default: {
      // Rendered into char zBuffer[200] by sqlite3_snprintf: 199 bytes at most.
      std::string text = sqlite_format_3f(sql::to_double(v));
      if (text.size() > 199) text.resize(199);
      return text;
    }
  }
}

// A fresh in-memory database and a session on it.
class Engine {
 public:
  Engine() {
    StorageOptions create;
    create.create = true;
    Result<std::unique_ptr<Database>> opened = Database::open(vfs_, "slt.db", create);
    if (!opened.ok()) throw std::runtime_error("cannot open the SLT database: " + opened.status().to_string());
    db_ = std::move(opened).value();
    session_ = std::make_unique<api::Session>(*db_);
  }
  ~Engine() {
    session_.reset();
    db_.reset();
  }
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;
  api::Session& session() { return *session_; }

 private:
  MemoryVfs vfs_;
  std::unique_ptr<Database> db_;
  std::unique_ptr<api::Session> session_;
};

bool unsupported(const Status& s) {
  return s.code() == StatusCode::kUnsupported && s.detail() != StatusDetail::kReadOnly;
}

// The statements of `sql` as sqlite-mt's parser splits them; a text that
// does not parse runs to the next ';' token (as sql_differential's
// split_statements).
std::vector<std::string> statements_of(std::string_view sql) {
  std::vector<std::string> out;
  while (!sql.empty()) {
    const sql::ParseResult parsed = sql::parse_statement(sql);
    std::size_t end = parsed.tail;
    if (!parsed.status.ok()) {
      const std::string text(sql);  // NUL-terminated for the lexer
      const auto* z = reinterpret_cast<const unsigned char*>(text.c_str());
      std::size_t at = 0;
      while (at < text.size()) {
        sql::Tk type = sql::Tk::kIllegal;
        std::size_t n = sql::get_token(z + at, &type);
        if (n == 0) n = 1;
        at += n;
        if (type == sql::Tk::kSemi) break;
      }
      end = std::min(at, sql.size());
    } else if (!parsed.has_statement) {
      break;
    }
    if (end == 0) end = sql.size();
    out.emplace_back(sql.substr(0, end));
    sql.remove_prefix(end);
  }
  return out;
}

// sqlite3_exec: every statement of `sql` until one fails. `*last`: the
// failing one was the text's last statement.
Status exec(api::Session& session, std::string_view sql, bool* last) {
  const std::vector<std::string> pieces = statements_of(sql);
  *last = true;
  for (std::size_t i = 0; i < pieces.size(); ++i) {
    *last = i + 1 == pieces.size();
    Result<std::unique_ptr<api::Statement>> prepared = session.prepare(pieces[i]);
    if (!prepared.ok()) return prepared.status();
    if (prepared.value() == nullptr) continue;
    for (;;) {
      const Result<bool> row = prepared.value()->step();
      if (!row.ok()) return row.status();
      if (!row.value()) break;
    }
  }
  return Status::Ok();
}

}  // namespace

int SltResult::count(SltOutcome outcome) const {
  return static_cast<int>(std::count_if(records.begin(), records.end(),
                                        [outcome](const SltRecord& r) { return r.outcome == outcome; }));
}

std::string sqlite_format_3f(double r) {
  // sqlite3_str_vappendf, etFLOAT with precision 3, no flags.
  const sql::FpDecode s = sql::fp_decode(r, -3, 16);
  if (s.special == 1) return s.sign == '-' ? "-Inf" : "Inf";
  if (s.special == 2) return "NaN";
  std::string out;
  if (s.sign == '-') out += '-';
  int e2 = s.decimal_point - 1;
  int j = 0;
  if (e2 < 0) {
    out += '0';
  } else {
    for (; e2 >= 0 && j < s.n; ++j, --e2) out += s.digits[static_cast<std::size_t>(j)];
    if (e2 >= 0) {
      out.append(static_cast<std::size_t>(e2 + 1), '0');
      e2 = -1;
    }
  }
  out += '.';
  int precision = 3;
  if (e2 < -1) {
    const int nn = std::min(-1 - e2, precision);
    out.append(static_cast<std::size_t>(nn), '0');
    precision -= nn;
  }
  if (precision > 0) {
    const int nn = std::min(s.n - j, precision);
    if (nn > 0) {
      out.append(s.digits, static_cast<std::size_t>(j), static_cast<std::size_t>(nn));
      precision -= nn;
    }
    out.append(static_cast<std::size_t>(precision), '0');
  }
  return out;
}

SltResult run_slt(std::string_view text) {
  SltResult result;
  Engine engine;
  Script script(text);
  int hash_threshold = 8;  // DEFAULT_HASH_THRESHOLD, until a hash-threshold record
  std::string degraded;  // why the records from here on are skipped
  while (script.find_start_of_next_record()) {
    std::vector<std::string> token = script.tokens();
    SltRecord record;
    record.line = script.start_line();
    bool excluded = false;
    while (token[0] == "skipif" || token[0] == "onlyif") {
      const bool match = same_name(token[1], "SQLite");
      if (token[0] == "skipif" ? match : !match) excluded = true;
      script.next_line();
      token = script.tokens();
    }
    if (excluded) {
      record.outcome = SltOutcome::kNotForSqlite;
      result.records.push_back(record);
      continue;
    }
    if (token[0] == "hash-threshold") {
      hash_threshold = std::atoi(token[1].c_str());
      continue;
    }
    if (token[0] == "halt") break;
    if (token[0] == "statement") {
      std::string sql;
      while (script.next_line() && !script.line().empty()) {
        if (!sql.empty()) sql += '\n';
        sql += script.line();
      }
      if (!degraded.empty()) {
        record.outcome = SltOutcome::kSkip;
        record.reason = degraded;
        result.records.push_back(record);
        continue;
      }
      if (token[1] != "ok" && token[1] != "error") {
        record.outcome = SltOutcome::kFail;
        record.reason = "statement argument should be 'ok' or 'error'";
        result.records.push_back(record);
        continue;
      }
      const bool expect_error = token[1] == "error";
      bool last = true;
      const Status status = exec(engine.session(), sql, &last);
      if (unsupported(status)) {
        record.outcome = SltOutcome::kSkip;
        record.reason = status.message();
        // Where an error was expected SQLite failed too, so the state agrees,
        // provided the refused statement was the record's last.
        if (!expect_error || !last) degraded = "after a skipped or failed statement";
      } else if (status.ok() == expect_error) {
        record.outcome = SltOutcome::kFail;
        record.reason = expect_error ? "statement succeeded, an error was expected"
                                     : "statement failed: " + status.to_string();
        degraded = "after a skipped or failed statement";
      }
      result.records.push_back(record);
      continue;
    }
    if (token[0] != "query") {
      record.outcome = SltOutcome::kFail;
      record.reason = "unknown record type: " + token[0];
      result.records.push_back(record);
      break;
    }
    const std::string types = token[1];
    const std::string sort = token[2];
    if (types.empty() || types.find_first_not_of("TIR") != std::string::npos) {
      record.outcome = SltOutcome::kFail;
      record.reason = types.empty() ? "missing type string" : "unknown character in type string";
      result.records.push_back(record);
      continue;  // as sqllogictest: the rest of the record is passed over
    }
    std::string sql;
    while (!script.next_is_blank() && script.next_line() && !script.line().empty() && script.line() != "----") {
      if (!sql.empty()) sql += '\n';
      sql += script.line();
    }
    if (script.line() == "----") script.next_line();
    std::vector<std::string> expected;
    while (!script.line().empty()) {
      expected.push_back(script.line());
      if (!script.next_line()) break;
    }
    if (!degraded.empty()) {
      record.outcome = SltOutcome::kSkip;
      record.reason = degraded;
      result.records.push_back(record);
      continue;
    }
    // sqliteQuery: the first statement, its column count, its rows.
    std::vector<std::string> values;
    Status status = Status::Ok();
    std::string step_error;  // an error that ended the rows
    Result<std::unique_ptr<api::Statement>> prepared = engine.session().prepare(sql);
    if (!prepared.ok()) {
      status = prepared.status();
    } else if (prepared.value() == nullptr ||
               static_cast<std::size_t>(prepared.value()->column_count()) != types.size()) {
      record.outcome = SltOutcome::kFail;
      record.reason = "wrong number of result columns";
      result.records.push_back(record);
      continue;
    } else {
      api::Statement& st = *prepared.value();
      for (;;) {
        const Result<bool> row = st.step();
        if (!row.ok()) {
          // sqliteQuery steps while there are rows: an error ends them and
          // the rows read so far are compared (UNSUPPORTED is a skip).
          if (unsupported(row.status())) status = row.status();
          step_error = row.status().to_string();
          break;
        }
        if (!row.value()) break;
        for (std::size_t c = 0; c < types.size(); ++c) values.push_back(render(st.column(static_cast<int>(c)), types[c]));
      }
    }
    if (unsupported(status)) {
      record.outcome = SltOutcome::kSkip;
      record.reason = status.message();
      result.records.push_back(record);
      continue;
    }
    if (!status.ok()) {
      record.outcome = SltOutcome::kFail;
      record.reason = "query failed: " + status.to_string();
      result.records.push_back(record);
      continue;
    }
    // The sort, as qsort with rowCompare.
    if (sort == "rowsort" && !types.empty()) {
      std::vector<std::vector<std::string>> rows;
      for (std::size_t i = 0; i + types.size() <= values.size(); i += types.size()) {
        rows.emplace_back(values.begin() + static_cast<std::ptrdiff_t>(i),
                          values.begin() + static_cast<std::ptrdiff_t>(i + types.size()));
      }
      std::sort(rows.begin(), rows.end());
      values.clear();
      for (auto& row : rows) {
        for (auto& v : row) values.push_back(std::move(v));
      }
    } else if (sort == "valuesort") {
      std::sort(values.begin(), values.end());
    } else if (!sort.empty() && sort != "nosort") {
      record.outcome = SltOutcome::kFail;
      record.reason = "unknown sort method: " + sort;
      result.records.push_back(record);
      continue;
    }
    if (hash_threshold > 0 && values.size() > static_cast<std::size_t>(hash_threshold)) {
      Md5 md5;
      for (const std::string& v : values) {
        md5.add(v);
        md5.add("\n");
      }
      const std::string hash = std::to_string(values.size()) + " values hashing to " + md5.hex();
      if (expected.empty() || expected[0] != hash) {
        record.outcome = SltOutcome::kFail;
        record.reason = "wrong result hash: " + hash;
      }
    } else if (values != expected) {
      record.outcome = SltOutcome::kFail;
      record.reason = "wrong result: " + std::to_string(values.size()) + " values where " +
                      std::to_string(expected.size()) + " are expected";
      for (std::size_t i = 0; i < values.size() && i < expected.size(); ++i) {
        if (values[i] != expected[i]) {
          record.reason += "; value " + std::to_string(i) + " is [" + values[i] + "], expected [" + expected[i] + "]";
          break;
        }
      }
    }
    if (record.outcome == SltOutcome::kFail && !step_error.empty()) record.reason += " (the rows ended with " + step_error + ")";
    result.records.push_back(record);
  }
  return result;
}

}  // namespace conformance
}  // namespace sqlite_mt
