// sqlite_mt_sqldiff (roadmap M4-11a): runs one SQL workload on the pinned
// SQLite and on sqlite-mt, statement by statement, and reports every
// difference (ADR-0009 layer 1).
//
//   sqlite_mt_sqldiff FILE.sql            a script ('-' reads standard input)
//   sqlite_mt_sqldiff --generate SEED N   the generator's workload for SEED
//   add --print to show every statement and its verdict, --dump to print
//   the workload as a script without running it
//
// Exit status: 0 without differences, 1 with any, 2 for bad arguments.

#include "conformance/sql_differential.h"
#include "conformance/sql_generator.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

int usage() {
  std::cerr << "usage: sqlite_mt_sqldiff [--print] FILE.sql | -\n"
               "       sqlite_mt_sqldiff [--print | --dump] --generate SEED COUNT\n";
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  using sqlite_mt::conformance::SqlDifferential;
  bool print = false;
  bool dump = false;
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--dump") == 0) {
      dump = true;
    } else if (std::strcmp(argv[i], "--print") == 0) {
      print = true;
    } else {
      args.emplace_back(argv[i]);
    }
  }
  std::vector<std::string> texts;
  if (args.size() == 3 && args[0] == "--generate") {
    sqlite_mt::conformance::SqlGenerator gen(std::strtoull(args[1].c_str(), nullptr, 10));
    texts = gen.schema();
    const long count = std::strtol(args[2].c_str(), nullptr, 10);
    for (long i = 0; i < count; ++i) texts.push_back(gen.statement());
  } else if (args.size() == 1) {
    std::string script;
    if (args[0] == "-") {
      script.assign(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
    } else {
      std::ifstream in(args[0], std::ios::binary);
      if (!in) {
        std::cerr << "cannot read " << args[0] << "\n";
        return 2;
      }
      script.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    texts.push_back(script);
  } else {
    return usage();
  }

  if (dump) {
    for (const std::string& text : texts) std::cout << text << ";\n";
    return 0;
  }
  SqlDifferential d;
  std::map<std::string, int> verdicts;
  int index = 0;
  for (const std::string& text : texts) {
    for (const std::string& statement : sqlite_mt::conformance::split_statements(text)) {
      const SqlDifferential::Result r = d.run(statement);
      ++verdicts[sqlite_mt::conformance::verdict_name(r.verdict)];
      const bool bad = r.verdict == SqlDifferential::Verdict::kDifferent || r.verdict == SqlDifferential::Verdict::kGap;
      if (print || bad) {
        std::cout << "[" << index << "] " << sqlite_mt::conformance::verdict_name(r.verdict) << ": " << statement
                  << "\n";
        if (!r.detail.empty()) std::cout << "    " << r.detail << "\n";
        if (print && !r.sqlite.rows.empty()) std::cout << "    " << sqlite_mt::conformance::show_rows(r.sqlite.rows) << "\n";
      }
    }
    ++index;
  }
  std::cout << "SQLite " << sqlite_mt::conformance::sqlite_version() << ":";
  for (const auto& [name, count] : verdicts) std::cout << " " << name << " " << count;
  std::cout << "\n";
  return verdicts["different"] + verdicts["gap"] > 0 ? 1 : 0;
}
