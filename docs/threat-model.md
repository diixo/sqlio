# Threat model

**Status:** Draft for M0 owner review. **Requirements:** NFR-SEC-01…03, FR-DUR-05, FR-DUR-06. **Spec:** §10.

## What we protect

Committed data (integrity and durability), the host process (memory safety, availability), and information in the database (no leaks through logs or errors).

## Trust boundaries and assumptions

- The engine runs inside the host process with its privileges; the host application is trusted.
- **SQL text and bound values are untrusted.** They may come from end users through the application.
- **Database, WAL and lock files are untrusted input.** A file may be truncated, corrupted, crafted by an attacker, or come from an incompatible version.
- Other local users are kept out by OS file permissions; the engine does not defend against a local user who can already write the database files (assumption A1, owner to confirm).
- The filesystem and storage honour the sync primitive named in the file format spec; network filesystems are out of scope (spec §2).

## Threats and mitigations

| # | Threat | Mitigation | Verified by |
|---|---|---|---|
| T1 | Crafted DB/WAL file causes out-of-bounds read/write, huge allocation or infinite loop | Bounded `ByteReader`; every length/offset checked (INV-10); allocation limits; cycle detection in page chains; checksums | Unit tests, fuzzing (M1 codec, M3 pages/WAL), ASan |
| T2 | Corrupt or incompatible file is "repaired" destructively, or a SQLite file with unsupported content is damaged by our writes | Magic and version checks; `CORRUPT` / `INCOMPATIBLE_FORMAT` errors; no automatic conversion; unsupported content opens read-only (CON-08, ADR-0007) | Fault-injection tests and SQLite round trips with `PRAGMA integrity_check` (M3) |
| T3 | Hostile SQL exhausts memory or CPU (deep nesting, huge literals, cartesian joins) | Limits on SQL length, nesting depth, bind count, blob size, result buffering; interrupt flag (NFR-SEC-02) | Parser fuzzing (M4), limit tests |
| T4 | SQL injection through string building in our own layers (Python driver, Django backend) | Real value binding everywhere; Django placeholders translated without touching literals (spec §9) | Python and Django tests (M5–M6) |
| T5 | Another process (or local user) holds the lock file, blocking the database | Open fails with `BUSY_TIMEOUT` after the configured timeout, never waits forever; lock file created with the same permissions as the database | Process-lock tests (M3) |
| T6 | A forked or spawned child inherits handles and keeps the lock or writes the WAL | Non-inheritable handles; I/O-free close path after `fork()` (architecture §7) | Fork tests on POSIX (M3) |
| T7 | Sidecar files (WAL, lock) created with wider permissions than the database expose data | Create sidecars with the main file's permissions | Permission tests (M3) |
| T8 | Logs or error messages leak data or secrets | `Status` messages carry no user data; SQL text not logged by default (NFR-SEC-03) | Unit tests on messages, review checklist |
| T9 | Loading native code through SQL | No extension loading, no `load_extension` (spec §10) | Matrix entry ❌; test that it fails |
| T10 | Ambiguous commit outcome reported as success or rollback | `COMMIT_OUTCOME_UNKNOWN`; read-only-until-reopen state (architecture §2) | Crash injection (M3) |
