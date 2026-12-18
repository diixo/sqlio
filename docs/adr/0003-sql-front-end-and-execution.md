# ADR-0003: SQL front end and execution — independent C++17 parser and iterator executor

**Status:** Accepted (2026-12-18, project owner, M0 review). **Requirements:** FR-SQL-01…05, CON-05, NFR-SEC-01. **Spec:** §7.

## Context

The specification allows reusing properly licensed SQLite source components if the owner approves provenance and an ADR shows their dependencies can be isolated; otherwise components are written independently (§7). SQLite's source is in the public domain, so licensing is not the obstacle — coupling is.

## Options considered

1. **Reuse SQLite's Lemon-generated parser.** Mature grammar and exact error behaviour. But the generated parser drives SQLite's own `Parse` context, expression trees and code generator for its bytecode VM (VDBE) directly from grammar actions. Isolating it means rewriting every action and carrying a large C code base that must be kept apart from the runtime (CON-05).
2. **Parser generator (ANTLR 4 C++ runtime, Bison C++).** Grammar files are readable, but they add a runtime dependency or a build-time tool, generated code is hard to fuzz meaningfully, and error messages need extra work.
3. **Hand-written lexer and recursive-descent parser in C++17 producing our own AST** — recommended. The MVP grammar is small; we control limits (SQL length, nesting depth, bind count), error messages and unsupported-feature errors (FR-SQL-04); no dependencies; easy to fuzz.

**Execution model:**

- *Bytecode virtual machine* like SQLite's VDBE: compact and fast, but a large design up front.
- *Tree of pull-based iterator operators* ("Volcano"): simple, testable per operator, and a natural base for parallel operators (exchange) in M7. Recommended.

## Decision

Write the lexer, parser, binder and planner independently in C++17 (option 3) and execute with pull-based iterator operators. Use SQLite's grammar documentation and the pinned stock SQLite only as a reference, through differential tests in separate test tools. Typing follows SQLite's storage classes and affinity rules (requirements §5 item 1).

## Consequences

- Grammar coverage grows only as tests demand it; the compatibility matrix tracks what is implemented.
- Error messages will differ from SQLite's text; error *classes* must match where the Python driver and Django depend on them.
- Performance work on the executor (vectorisation, compiled expressions) waits until correctness gates pass (spec §13).
