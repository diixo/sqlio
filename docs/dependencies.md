# Third-party dependencies

Every third-party component, its pinned version and license (NFR-DEP-01). A pull request that adds, removes or upgrades a dependency updates this file and `cmake/Dependencies.cmake` together.

| Component | Version | License | Used for | Linked into the engine? | Pinning |
|---|---|---|---|---|---|
| [GoogleTest](https://github.com/google/googletest) | 1.17.0 | BSD-3-Clause | Unit tests (`tests/unit`) | No, tests only | `FetchContent` URL of the release tag archive, `SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c` |
| [SQLite](https://www.sqlite.org/) amalgamation | 3.55.0 | Public domain | Test oracle (ADR-0007, roadmap M3-3): tests create databases with SQLite and, once sqlite-mt writes files (M3-8 onward), check them with `PRAGMA integrity_check` (`tests/support/sqlite_oracle.h`); the SQL value tests (M4-2) and the differential fuzz target `sql_value_fuzz` compare results with it | No, tests only (static library `sqlite3_oracle`, built without our warning flags and without sanitizer instrumentation; a configure check fails if the engine links it or `src/`/`include/` include `sqlite3.h`) | `FetchContent` URL `https://www.sqlite.org/2026/sqlite-amalgamation-3550000.zip`, enforced `SHA256=c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782`; its SHA3-256 was checked once by hand against the value sqlite.org publishes (`d1ae05ff…4214`) |
| [SQLite](https://www.sqlite.org/) source tree | 3.55.0 | Public domain | Conformance toolset only (ADR-0009, `tests/conformance`, option `SQLITE_MT_CONFORMANCE`): its database files (`test/fuzzdata*.db` and the hex dumps in `test/*.test`) are read by both engines; nothing of it is compiled | No, tests only (files only) | `FetchContent` URL `https://www.sqlite.org/2026/sqlite-src-3550000.zip`, enforced `SHA256=253298b330bb5c78035db3334610b7aad3f03f92f6079a667ab22d58e3c91a8f`; its SHA3-256 was checked once by hand against the value sqlite.org publishes (`1f452f4e…3f0f`) |
| [SQL Logic Test](https://www.sqlite.org/sqllogictest) files (subset) | mirror `gregrahn/sqllogictest` commit `c93ac41` | No notice on the scripts; the driver `sqllogictest.c` says free software, no attribution required, GPL/BSD/MIT/CC0 at the user's choice (`slt_sqlite.c`: GPL v2); redistribution of the scripts under the driver's terms is the project's reading, **to be confirmed by the owner before a release** (no sqllogictest code is copied) | Conformance toolset only (ADR-0009 as amended by M4-11b): 27 scripts run by `tests/conformance/slt_test.cpp` and `sqlite_mt_slt` | No, tests only (data files) | **Committed** in `tests/conformance/slt/` (23.4 MB, byte for byte, `-text` in `.gitattributes`), each file's SHA-256 listed in its README.md and checked by `SltFilesTest.TheFilesAreThePublishedOnes`; taken from the GitHub mirror because sqlite.org's fossil server refused automated requests (owner decision, 2026-12-22) |

The engine library itself has no third-party runtime dependencies.

## Build tools (not redistributed)

| Tool | Minimum | Notes |
|---|---|---|
| CMake | 3.20 | Presets file version 2 |
| Ninja | any recent | Generator used by all presets |
| C++ compiler | C++17 | MSVC 2022, GCC, Clang, AppleClang (ADR-0005) |
| scikit-build-core | from M5 | PEP 517 backend for the Python package, drives the CMake build (ADR-0006); pinned in `pyproject.toml` when added |
| cibuildwheel | from M5 | Builds and tests the platform wheels in CI (ADR-0006); pinned in the workflow when added |
