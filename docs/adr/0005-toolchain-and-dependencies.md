# ADR-0005: Toolchain, CI matrix and dependency policy

**Status:** Accepted (2026-12-18, project owner, M0 review). **Requirements:** CON-01, CON-02, NFR-PORT-01, NFR-REL-01, NFR-DEP-01. **Spec:** §3, §11.

## Context

The only local toolchain is MSVC 14.44 (Visual Studio 2022 Build Tools 17.14) with its bundled CMake 3.31 and Ninja, on Windows 11 x64 (Intel i7-12700H, 14 cores / 20 threads, 32 GB). There is no local GCC, Clang or ThreadSanitizer, and no `gh` CLI. Python 3.10 (end of life since October 2026) and Django 5.2.4 are installed; Python 3.11+ is needed before M5.

## Decision

- **Build:** CMake ≥ 3.20 with presets (`CMakePresets.json`) for `msvc-debug`, `msvc-release`, `linux-gcc`, `linux-clang`, `asan`, `tsan`. Ninja generator. Warnings as errors in CI (`/W4 /permissive-` on MSVC, `-Wall -Wextra -Wpedantic` on GCC/Clang). `CMAKE_CXX_EXTENSIONS OFF` everywhere.
- **Strict C++17:** every target uses `cxx_std_17`; CI builds once with `-std=c++17` under GCC and Clang and once under MSVC `/std:c++17`, so a C++20 feature fails at least one job.
- **CI matrix (required for merging from M1):** Windows/MSVC, Linux/GCC, Linux/Clang, macOS/AppleClang; Linux ASan+UBSan and Linux TSan jobs. ARM64 runners when available.
- **Tests:** GoogleTest, pinned to a release tag and fetched with CMake `FetchContent` using a verified archive hash. Google Benchmark the same way from M7. pybind11 not needed ([ADR-0004](0004-python-bindings.md)).
- **Dependency register:** `docs/dependencies.md` lists every third-party component with version, license, hash and purpose. Adding one needs a pull request that updates it.
- **Local development:** Windows/MSVC. Concurrency changes are not considered verified until the CI TSan job passes. Adding WSL with GCC/Clang locally is recommended but optional.

## Consequences

- Fetching GoogleTest needs network access at the first configure; an offline mirror or vendored copy can replace it later without changing the tests.
- Without a local TSan, data races found in CI need a CI round-trip to reproduce; deterministic interleaving tests reduce that dependence.
- Opening pull requests and reading CI results from the agent requires installing `gh` and signing in.

### Amendment (2026-12-22, project owner)

macOS/AppleClang is no longer a required check. Hosted macOS runners were often unavailable: a job no runner took was cancelled after about 15 minutes and turned the whole CI run red with nothing tested (for example runs 51011439765 and 51070258195). The job moved to its own workflow, `.github/workflows/macos.yml`, started by hand (`workflow_dispatch`); the required matrix keeps Windows/MSVC, Linux/GCC, Linux/Clang, the sanitizers, the conformance jobs, the minimum CMake version and the fuzzers. The macOS workflow is to be run again once the current tasks are done; the preset `macos-clang` stays, and code is still written to build there.
