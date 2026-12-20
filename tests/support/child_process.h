#ifndef SQLITE_MT_TESTS_SUPPORT_CHILD_PROCESS_H
#define SQLITE_MT_TESTS_SUPPORT_CHILD_PROCESS_H

// Runs one test of this test binary in a child process (a real second
// process on every platform, not a fork: the child shares no state with
// the parent). The child test reads its instructions from an environment
// variable and is skipped when the variable is not set.

#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string>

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
#include <sys/wait.h>
#include <unistd.h>

#include <vector>
#else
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

// Runs `test` (a full gtest name) of this binary in a child process with
// `variable` set to `value`; returns the child's exit code (0: the test
// passed), or -1 if it could not be run.
inline int run_test_in_child(const std::string& test, const std::string& variable, const std::string& value) {
  const std::string exe = self_executable();
  const std::string filter = "--gtest_filter=" + test;
#ifdef _WIN32
  const auto widen = [](const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
  };
  // The environment is inherited; the variable is set for the child only.
  if (!SetEnvironmentVariableW(widen(variable).c_str(), widen(value).c_str())) return -1;
  std::wstring command = L"\"" + widen(exe) + L"\" " + widen(filter);
  STARTUPINFOW startup{};
  startup.cb = sizeof startup;
  PROCESS_INFORMATION process{};
  const BOOL started = CreateProcessW(nullptr, &command[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                                      &startup, &process);
  SetEnvironmentVariableW(widen(variable).c_str(), nullptr);
  if (!started) return -1;
  CloseHandle(process.hThread);
  if (WaitForSingleObject(process.hProcess, 60000) != WAIT_OBJECT_0) {
    TerminateProcess(process.hProcess, 99);
    CloseHandle(process.hProcess);
    return -1;
  }
  DWORD code = 0;
  GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hProcess);
  return static_cast<int>(code);
#else
  // Set before the fork (only async-signal-safe calls between fork and exec
  // in a process with threads), for the child to inherit.
  if (::setenv(variable.c_str(), value.c_str(), 1) != 0) return -1;
  const pid_t pid = ::fork();
  if (pid == 0) {
    // A fresh image (exec): nothing of the parent's state survives.
    ::execl(exe.c_str(), exe.c_str(), filter.c_str(), static_cast<char*>(nullptr));
    ::_exit(127);
  }
  ::unsetenv(variable.c_str());
  if (pid < 0) return -1;
  int status = 0;
  if (::waitpid(pid, &status, 0) != pid) return -1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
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
