# ADR-0004: Python bindings — CPython limited API over the project C ABI

**Status:** Accepted (2026-12-18, project owner, M0 review). **Requirements:** FR-PY-01…03, CON-04. **Spec:** §8.2.

## Options considered

1. **pybind11** (pinned release). Convenient C++ binding of classes and exceptions. Each CPython minor version needs its own wheel per platform; the binding code links against C++ engine internals unless we bind the façade only.
2. **nanobind.** Smaller and faster than pybind11, C++17. Stable-ABI wheels only for Python 3.12+, which does not cover the proposed 3.11–3.14 range.
3. **CPython C API module over our own C ABI**, built with the limited API (`Py_LIMITED_API` for 3.11, one `abi3` wheel per platform covers 3.11+) — recommended.

## Decision

Build the extension module in C++17 against the CPython limited API, calling only the public C ABI (FR-API-01). The DB-API layer (`Connection`, `Cursor`, exceptions, adapters) is written in Python on top of a thin native module. How the package is built, which wheels are produced and how it is distributed is [ADR-0006](0006-python-packaging.md).

## Rationale

- The public C ABI gets real use and tests from day one of M5, before any C consumer exists.
- One wheel per OS/architecture instead of one per Python version.
- GIL handling is explicit: convert and pin arguments, release the GIL around every engine call that can block or run long, reacquire it before touching Python objects (FR-PY-02).
- No third-party binding dependency (NFR-DEP-01).

## Consequences

- More hand-written reference-counting code than with pybind11; covered by tests under a debug CPython build and ASan where available.
- The buffer protocol is part of the limited API from Python 3.11, so `bytes`, `bytearray` and `memoryview` BLOB parameters are read without an extra copy. (Python 3.10 reached end of life in October 2026 and is not supported.)
- Free-threaded CPython builds (3.13t, and 3.14t where they became officially supported) cannot load `abi3` modules; they need separate non-limited builds and are out of scope until tested separately (spec §8.2).
