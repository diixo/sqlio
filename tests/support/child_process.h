#ifndef SQLITE_MT_TESTS_SUPPORT_CHILD_PROCESS_H
#define SQLITE_MT_TESTS_SUPPORT_CHILD_PROCESS_H

// Runs one test of this test binary in a child process (a real second
// process on every platform, not a fork: the child shares no state with
// the parent). The child test reads its instructions from an environment
// variable and is skipped when the variable is not set.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <cerrno>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>

#include <vector>
#else
#include <cerrno>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>

#include <vector>
#endif

namespace sqlite_mt {
namespace test_support {

// The path of the running test binary.
inline std::string self_executable() {
#ifdef _WIN32
  wchar_t buffer[32768];
  const DWORD n = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(sizeof buffer / sizeof buffer[0]));
  if (n == 0 || n >= sizeof buffer / sizeof buffer[0]) throw std::runtime_error("GetModuleFileNameW failed");
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<std::size_t>(bytes), '\0');
  WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(n), &out[0], bytes, nullptr, nullptr);
  return out;
#elif defined(__APPLE__)
  std::uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::vector<char> buffer(size + 1, '\0');
  if (_NSGetExecutablePath(buffer.data(), &size) != 0) throw std::runtime_error("_NSGetExecutablePath failed");
  return std::string(buffer.data());
#else
  std::vector<char> buffer(4096, '\0');
  const ssize_t n = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  if (n <= 0) throw std::runtime_error("readlink /proc/self/exe failed");
  return std::string(buffer.data(), static_cast<std::size_t>(n));
#endif
}

// The exit code a child test ends with when it ran and passed (gtest's own
// 0 also means "skipped" or "no test matched", so it proves nothing).
constexpr int kChildPassed = 42;

// Ends a child test: kChildPassed if it passed, else 1. Call it last.
[[noreturn]] inline void exit_child(bool failed) {
  std::fflush(stdout);
  std::fflush(stderr);
  std::_Exit(failed ? 1 : kChildPassed);
}

// Runs 	est (a full gtest name) of this binary in a child process with
// ariable set to alue (and gtest's sharding variables cleared); returns
// the child's exit code, kChildPassed if it ran and passed, or -1 if it
// could not be run or did not end within 60 seconds (then it is killed).
inline int run_test_in_child(const std::string& test, const std::string& variable, const std::string& value) {
  const std::string exe = self_executable();
  const std::string filter = "--gtest_filter=" + test;
  const char* const sharding[] = {"GTEST_SHARD_INDEX", "GTEST_TOTAL_SHARDS"};
#ifdef _WIN32
  const auto widen = [](const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
  };
  // The environment is inherited: set for the child, restored after.
  std::wstring saved[2];
  bool had[2] = {false, false};
  for (int i = 0; i < 2; ++i) {
    wchar_t buffer[64];
    const DWORD n = GetEnvironmentVariableW(widen(sharding[i]).c_str(), buffer, 64);
    had[i] = n > 0 && n < 64;
    if (had[i]) saved[i] = buffer;
    SetEnvironmentVariableW(widen(sharding[i]).c_str(), nullptr);
  }
  if (!SetEnvironmentVariableW(widen(variable).c_str(), widen(value).c_str())) return -1;
  std::wstring command = L"\"" + widen(exe) + L"\" " + widen(filter);
  STARTUPINFOW startup{};
  startup.cb = sizeof startup;
  // The child writes to our output, so that its failures show in the log.
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
  startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
  PROCESS_INFORMATION process{};
  const BOOL started = CreateProcessW(nullptr, &command[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                                      &startup, &process);
  SetEnvironmentVariableW(widen(variable).c_str(), nullptr);
  for (int i = 0; i < 2; ++i) {
    if (had[i]) SetEnvironmentVariableW(widen(sharding[i]).c_str(), saved[i].c_str());
  }
  if (!started) return -1;
  CloseHandle(process.hThread);
  if (WaitForSingleObject(process.hProcess, 60000) != WAIT_OBJECT_0) {
    TerminateProcess(process.hProcess, 99);
    WaitForSingleObject(process.hProcess, 10000);
    CloseHandle(process.hProcess);
    return -1;
  }
  DWORD code = 0;
  GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hProcess);
  return static_cast<int>(code);
#else
  // Set before the fork (only async-signal-safe calls between fork and exec
  // in a process with threads), for the child to inherit; restored after.
  std::string saved[2];
  bool had[2] = {false, false};
  for (int i = 0; i < 2; ++i) {
    if (const char* v = std::getenv(sharding[i])) {
      had[i] = true;
      saved[i] = v;
    }
    ::unsetenv(sharding[i]);
  }
  if (::setenv(variable.c_str(), value.c_str(), 1) != 0) return -1;
  const pid_t pid = ::fork();
  if (pid == 0) {
    // A fresh image (exec): nothing of the parent's state survives.
    ::execl(exe.c_str(), exe.c_str(), filter.c_str(), static_cast<char*>(nullptr));
    ::_exit(127);
  }
  ::unsetenv(variable.c_str());
  for (int i = 0; i < 2; ++i) {
    if (had[i]) ::setenv(sharding[i], saved[i].c_str(), 1);
  }
  if (pid < 0) return -1;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  int status = 0;
  for (;;) {
    const pid_t done = ::waitpid(pid, &status, WNOHANG);
    if (done == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (done < 0 && errno != EINTR) return -1;
    if (std::chrono::steady_clock::now() > deadline) {
      ::kill(pid, SIGKILL);
      while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      return -1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
#endif
}
// The value of `variable` in this process ("" if not set).
inline std::string environment_value(const char* variable) {
#ifdef _MSC_VER
  char* raw = nullptr;
  std::size_t length = 0;
  if (_dupenv_s(&raw, &length, variable) != 0 || raw == nullptr) return "";
  const std::string text(raw);
  std::free(raw);
  return text;
#else
  const char* value = std::getenv(variable);
  return value != nullptr ? value : "";
#endif
}

}  // namespace test_support
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_SUPPORT_CHILD_PROCESS_H
