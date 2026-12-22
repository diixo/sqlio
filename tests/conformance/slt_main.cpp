// sqlite_mt_slt (roadmap M4-11b): runs SQL Logic Test files on sqlite-mt and
// reports, per file, the records that passed, were skipped (with the
// reasons) and failed (with their lines).
//
//   sqlite_mt_slt FILE.test...          counts, skip reasons and failures
//   sqlite_mt_slt --manifest DIR FILE... the lines of
//                                        tests/conformance/manifests/slt.txt
//                                        for the files (paths relative to DIR)
//
// Exit status: 0 without failures, 1 with any, 2 for bad arguments.

#include "conformance/slt_runner.h"

#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

int main(int argc, char** argv) {
  using sqlite_mt::conformance::SltOutcome;
  std::vector<std::string> files;
  std::string manifest_root;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) {
      manifest_root = argv[++i];
    } else {
      files.emplace_back(argv[i]);
    }
  }
  if (files.empty()) {
    std::cerr << "usage: sqlite_mt_slt [--manifest DIR] FILE.test...\n";
    return 2;
  }
  std::map<std::string, int> reasons;
  int failures = 0;
  for (const std::string& file : files) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
      std::cerr << "cannot read " << file << "\n";
      return 2;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const sqlite_mt::conformance::SltResult r = sqlite_mt::conformance::run_slt(text);
    std::string name = file;
    if (!manifest_root.empty() && name.rfind(manifest_root, 0) == 0) {
      name = name.substr(manifest_root.size());
      while (!name.empty() && (name[0] == '/' || name[0] == '\\')) name.erase(0, 1);
      for (char& c : name) {
        if (c == '\\') c = '/';
      }
    }
    std::cout << name << " pass=" << r.count(SltOutcome::kPass) << " skip=" << r.count(SltOutcome::kSkip)
              << " fail=" << r.count(SltOutcome::kFail) << " not-for-sqlite=" << r.count(SltOutcome::kNotForSqlite)
              << "\n";
    for (const auto& record : r.records) {
      if (record.outcome == SltOutcome::kSkip) ++reasons[record.reason];
      if (record.outcome == SltOutcome::kFail) {
        ++failures;
        std::cout << "fail " << name << ":" << record.line << " # " << record.reason << "\n";
      }
    }
  }
  if (manifest_root.empty()) {
    std::cout << "skip reasons:\n";
    for (const auto& [reason, count] : reasons) std::cout << "  " << count << "  " << reason << "\n";
  }
  return failures > 0 ? 1 : 0;
}
