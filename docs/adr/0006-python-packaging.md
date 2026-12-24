# ADR-0006: Python packaging — scikit-build-core, cibuildwheel, wheels on GitHub Releases first

**Status:** Accepted (2026-12-19, project owner). **Requirements:** FR-PY-03, NFR-DEP-01, CON-04. **Spec:** §8.2.

## Context

[ADR-0004](0004-python-bindings.md) decides *what* the Python module is: a C++17 extension built against the CPython limited API (`Py_LIMITED_API` for 3.11, one `abi3` wheel per platform) over the public C ABI, with the DB-API layer in Python. It does not decide how the package is built, which wheels CI produces, how other projects install it, or its name. FR-PY-03 requires platform wheels so that users never compile by hand on supported targets. The engine is built with CMake (ADR-0005), and the C ABI the module calls arrives in M4; the package itself is M5.

## Options considered

1. **PEP 517 backend:**
   - **scikit-build-core** drives the existing CMake build, supports limited-API wheels (`wheel.py-api = "cp311"` tags the wheel `cp311-abi3`), and `pip install .` builds from source with a compiler.
   - **setuptools** with a custom CMake extension class: more code of our own to keep working across setuptools releases.
   - **meson-python**: would add Meson as a second build system next to CMake.
2. **Wheel builds:**
   - **cibuildwheel** in GitHub Actions builds and tests wheels for every platform from one configuration (manylinux and musllinux containers, macOS and Windows runners), and installs each wheel into a clean environment to run the tests.
   - Hand-written per-platform jobs: the same work, repeated and easier to get subtly wrong (manylinux tags, repairing with auditwheel or delocate).
3. **Distribution:**
   - **GitHub Releases** first: wheels attached to a tagged release; other projects install them with `pip install <wheel URL>` (or `pip install git+https://github.com/diixo/sqlio`, which needs a C++ compiler).
   - **PyPI** from the start: the usual `pip install sqlio`, but publishing is public and hard to take back, and needs the name settled first.

## Decision

- The Python package is built by **scikit-build-core** from the project's CMake build: `pyproject.toml` at the repository root, `wheel.py-api = "cp311"` (limited API, one `abi3` wheel per platform covering Python 3.11+), the native module as a CMake target that links the engine statically.
- **cibuildwheel** in GitHub Actions builds wheels for Windows x64, Linux manylinux x86_64 and aarch64, and macOS arm64 and x86_64, and runs the Python test suite against each installed wheel.
- Wheels are published to **GitHub Releases** for tagged versions first. Publishing to **PyPI** is a later, separate owner decision (needs the name check below and a release policy). *Amended 2026-12-24 by the owner (M5-8b): the name `sqlio` was free on PyPI, and a tag the owner pushes (`v<version>`, the version in CMakeLists.txt) also uploads the release's wheels and sdist to PyPI, after the GitHub Release, by trusted publishing: PyPI accepts the workflow `wheels.yml` of `diixo/sqlio` in the GitHub environment `pypi` as the project's publisher, so no token is stored; the package is marked alpha. A version on PyPI can never be uploaded again, even after deletion.*
- Distribution name **`sqlio`**, import name **`sqlio`** (FR-PY-01: `import sqlio as sqlite3`). *Amended 2026-12-23 by the owner: the project, its library, C ABI and Python package were renamed from sqlite-mt (import `sqlite_mt`) to sqlio, to keep the SQLite trademark out of the product's name.* The name `sqlio` was free on PyPI when publishing was decided (2026-12-24, below); a pending trusted publisher does not reserve it, the first upload does.
- scikit-build-core and cibuildwheel are build-time tools only. Nothing from them is linked into the engine or the module (NFR-DEP-01, CON-04).

## Consequences

- One build system (CMake) for the engine, the tests and the Python module.
- Supported platforms get wheels and never compile; others can still `pip install` from source with a C++17 compiler and CMake.
- Free-threaded CPython builds cannot load `abi3` wheels (ADR-0004); they would need separate non-limited builds and stay out of scope until tested.
- Until the first tagged release reaches PyPI, dependent projects pin a wheel URL or a git reference instead of a version range; after it, `pip install sqlio`.

## Verification

- CI job (M5): cibuildwheel builds every wheel listed above; each is installed into a clean virtual environment and passes the Python tests (DB-API, GIL, lifetime).
- The wheel tags are checked to be `cp311-abi3-<platform>`, so one wheel serves every supported Python version.
- `pip install .` from a source checkout works on Windows (MSVC) and Linux (GCC).

## Revisit when

- scikit-build-core or cibuildwheel stops supporting a target platform or the limited API.
- Free-threaded CPython support is required (needs non-`abi3` wheels).
- The name `sqlio` is taken on PyPI before the first upload (the distribution name is then chosen again; the import name stays), or PyPI publishing has to stop.
