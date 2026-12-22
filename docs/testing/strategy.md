# Testing strategy

**Status:** Approved at the M0 review and kept current through M4. **Spec:** §11.

A requirement counts as implemented only when a test that cites its ID passes in CI. Stubs, TODOs and mocked critical paths do not count (spec §13).

## Test families

| Family | What it proves | Tooling | From |
|---|---|---|---|
| Unit | Byte codec, `Status`/`Result`, varints, checksums, ordered table, version chains, transaction state machine, error mapping | GoogleTest via CTest | M1 |
| Property | Random insert/update/delete/scan sequences give the same results as a trivially correct reference model; invariants hold after each step | GoogleTest + seeded PRNG; failing seed printed and replayable | M1 |
| Deterministic interleaving | Each anomaly and its expected outcome: lost update, write skew through point reads and through a scan with value-only updates, phantom insert and delete, delete plus insert in a scanned range, uniqueness race (reported as `CONSTRAINT`), read-only snapshot stability, read-your-own-writes, write-then-scan and `LIMIT` scan without self-conflict, cursor reading after commit (own writes included), statement-time uniqueness, insert vs concurrent insert-and-delete (`CONFLICT`), expired writer commit, GC with an old reader, snapshot registration racing GC | Test harness that steps transactions in a fixed order on separate threads with explicit barriers (C++17 `std::condition_variable`, no `std::barrier`) | M2 |
| Concurrency proof | Disjoint writers overlap in time and all commit | Per-transaction timestamps recorded *inside* the engine at first and last data operation; the test asserts overlap | M2 |
| History checking | Committed histories of small random concurrent workloads are serializable; the CTS order is a valid serial order | Recorder of operations, read results and constraint outcomes; checker replays committed read-write transactions in CTS order and read-only ones where the engine serialized them (snapshot or commit point) against the reference model (rowid allocation non-transactional) and compares every read and constraint outcome | M2 |
| SQL histories | Histories of N SQL connections are serializable in the engine's commit order, as SQLite sees them (FR-TX-01, FR-TX-03 to FR-TX-05) | Generated transactions from 2-8 connections; committed ones replayed on the pinned SQLite in commit order (read-only ones where serialized), the others at their snapshot, every statement's outcome compared; run under TSan in CI (ADR-0009 layer 4, `tests/conformance/sql_history`) | M4 |
| Stress and sanitizers | No data races, leaks or undefined behaviour under load | TSan and ASan/UBSan CI jobs run all unit, property and concurrency tests | M1 |
| Fault and crash injection | Acknowledged commits survive; no partial commits; corrupt files fail safely | Fault-injecting VFS that fails or "crashes" at every write, sync, checkpoint and truncate boundary; reopen and verify | M3 |
| Fuzzing | Parsers and decoders never crash or over-read | libFuzzer targets (Clang, Linux CI) for the byte reader, records, pages and B-trees, SQL values and SQL text (lexer, parser, binder, schema reading); WAL records are covered by crash and fault injection, not a fuzz target | M1 (codec), M4 (SQL) |
| Differential | Supported SQL gives the same results as pinned stock SQLite, as multisets unless ORDER BY is present | Separate test tool linking SQLite; corpus of SQL scripts | M4 |
| Python | DB-API behaviour, GIL release (threads make progress while one is in native code), object lifetime, error mapping | pytest against the built wheel | M5 |
| Django | `migrate`, ORM CRUD, `atomic()`, constraints, concurrent writes | Pinned Django 5.2 test project; selected parts of Django's own suite | M6 |
| Benchmarks | Fair committed throughput and latency vs SQLite WAL | Google Benchmark + Python harness; raw results stored | M7 |

## Rules

- Every bug fix starts with a test that fails before the fix.
- Concurrency tests have bounded timeouts and collect errors explicitly; a hang is a failure, not a skipped test.
- Random tests print their seed and run a fixed seed set in CI; other seeds run by environment variables (no scheduled nightly run yet).
- Tests run in this order locally: the narrowest affected test, then the module's tests, then all tests. CI always runs everything on the full matrix.
- A milestone gate is met only by CI evidence, recorded in [`../progress.md`](../progress.md) with the run link.
