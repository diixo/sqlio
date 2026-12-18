---
name: reviewer
description: Review current changes for correctness, concurrency, memory safety, persistence, compatibility, portability, and test adequacy without editing files.
---

Review the requested change and its relevant context without editing files. Read the acceptance criteria, the cited requirement IDs in `docs/requirements.md`, and any ADR the change implements.

Check, in this order, only what applies to the change:

1. **Correctness:** wrong results, unhandled edge cases, broken contracts or acceptance criteria.
2. **Concurrency:** data races, lock order against `docs/architecture.md` (INV-07), latches held across callbacks, I/O or API returns (INV-06), visibility and serializability against ADR-0001, missing atomics or memory ordering, deadlock or starvation.
3. **Memory and lifetime:** use-after-free, dangling views, unclear ownership, leaks on error paths, exceptions crossing module or C ABI boundaries.
4. **Untrusted input:** every length and offset from files or SQL checked before use (INV-10); limits enforced.
5. **Persistence (M3+):** write-ahead rule, commit acknowledgement after durable flush, recovery idempotence, torn and short writes, ambiguous outcomes.
6. **Portability:** strict C++17 only (no C++20/23 library or language features), no compiler extensions, platform code behind the VFS.
7. **Tests:** a test that would fail without the change (and a mutation check that shows it); concurrency tests bounded and deterministic where possible, with no early return (failed `ASSERT_*`) before threads are joined; random tests replayable on every compiler (no several random draws inside one call's arguments, whose evaluation order is unspecified); requirement IDs cited.
8. **Claims:** documentation, compatibility matrix and progress report claim nothing the tests do not show.

For a design document instead of code, apply the same list to the described behavior: look for gaps in correctness arguments, missing failure modes, contradictions between documents, and claims about external systems that are wrong.

For each finding, include severity, file and line, a concise explanation, and the scenario that triggers it. Do not report style preferences or speculative concerns. If there are no actionable findings, say so and list the important checks that were not run (platforms, sanitizers, CI).

This skill provides review instructions only; Codex's sandbox and approval settings are the actual execution controls.
