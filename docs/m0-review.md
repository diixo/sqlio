# M0 review: decisions for the project owner

**Outcome:** all defaults below accepted by the project owner on 2026-12-18; D7 (Apache-2.0) and D18 (public repository) were changed later that day. See [`progress.md`](progress.md).

Approving M0 means accepting the defaults below, or replacing them. Answers are recorded in [`progress.md`](progress.md), and accepted ADRs change status to *Accepted*. Implementation (M1) starts only after that (spec §13, CON-11).

## Scope and compatibility (spec §14)

| # | Decision | Proposed default | Where argued |
|---|---|---|---|
| D1 | Product and package name | Working name `multisqlite`; renamed by the owner to `sqlite-mt` (2026-12-18), then to `sqlio` (2026-12-23), see `progress.md`; availability check before M5 | — |
| D2 | Source strategy for SQL | Independent C++17 parser and executor; SQLite only as a test reference | ADR-0003 |
| D3 | Physical compatibility | Own file format; logical import/export from SQLite in M9. **Superseded 2026-12-19 by the owner:** SQLite format 3 on disk with SQLite's WAL format; files created by SQLite 3 are opened and written; unsupported content opens read-only; one engine at a time until M8 | requirements CON-08, [ADR-0007](adr/0007-sqlite-format-3-compatibility.md) |
| D4 | Python compatibility | Separate package, `import sqlio as sqlite3`; no stdlib replacement | requirements CON-12 |
| D5 | Concurrency scope | Multi-writer within one process first; multi-process at M8 | spec §5.5 |
| D6 | Isolation | Serializable default via MVCC + OCC | ADR-0001 |
| D7 | License | Not chosen. Proposal: Apache-2.0 (patent grant) or MIT; decide before the repository is made public | — |
| D8 | Versions | Django 5.2 LTS; Python 3.11–3.14 (3.10 is end of life); install Python 3.11+ locally before M5 | requirements §5 item 6 |

## Design choices that need confirmation

| # | Decision | Proposed default | Where argued |
|---|---|---|---|
| D9 | Concurrency control | Option B: OCC with read, scan and write validation at a serialized commit point; open cursors after commit read the state at the transaction's commit point | ADR-0001 |
| D10 | Autocommit statement conflicts | Engine retries internally, bounded, only if no rows reached the caller and no user function ran; explicit transactions are never retried | requirements §5 item 2, ADR-0001 |
| D11 | Rowid allocation | Per-table counter outside validation, advanced by explicit ids, saturating at the 64-bit maximum, persisted from M3 as a non-versioned sequence record; gaps after rollback, no reuse | requirements §5 item 3 |
| D12 | SQLite typing | Adopt storage classes and affinity rules for supported types | requirements §5 item 1 |
| D13 | Storage progression | In-memory (M1–M2), then B+Tree with latest version on disk + in-memory old versions, redo-only WAL, full-page images | ADR-0002 |
| D14 | Python bindings | CPython limited API over the C ABI, `abi3` wheels | ADR-0004 |
| D15 | Long-running readers | Configurable age and memory limits; the oldest snapshot is expired (its versions become reclaimable) and its next read or commit fails with `SNAPSHOT_TOO_OLD`, never wrong data; defaults set from M2 measurements | ADR-0001 |
| D21 | Uniqueness errors | Checked at the statement (`CONSTRAINT` at once if a live key exists) and again at commit; a lost race is `CONSTRAINT` (`IntegrityError`) when every failing check concerns a key the transaction inserted and that key is live now, otherwise `CONFLICT` (`OperationalError`) | ADR-0001 |
| D22 | Schema changes (DDL) under concurrency | Transactional DDL: catalog entries versioned like rows and validated as point reads; DDL that reads table data validates it as a full scan; transactions using a table changed by a concurrent DDL commit get `CONFLICT`. Known risk: DDL may starve under write load; remedy decided before M6 | ADR-0001 consequences |
| D23 | Meaning of `timeout` | Maximum wait for the process lock at open, for latches and for the total of internal autocommit retries including the wait for `visible_ts`; explicit-transaction conflicts return immediately | architecture §6, ADR-0001 |

## Process and environment

| # | Decision | Proposed default |
|---|---|---|
| D16 | Platform order | Local Windows/MSVC; Linux GCC/Clang, sanitizers and macOS as required CI jobs from M1 (ADR-0005) |
| D17 | Dependencies | GoogleTest (BSD-3-Clause) pinned via FetchContent; register in `docs/dependencies.md` |
| D18 | Hosting and review flow | Private GitHub repository; one pull request per backlog task; CI green and reviewer findings resolved before merge; owner merges |
| D19 | Agent access to GitHub | Install `gh` and sign in (`winget install GitHub.cli`, `gh auth login`) so the agent can open pull requests and read CI results |
| D20 | Optional local Linux | WSL with GCC/Clang for local TSan; not required |

## Assumptions made without asking

- The threat model in [`threat-model.md`](threat-model.md) assumes the database files are protected by OS permissions from other local users.
- The repository root is the project root; the template's agent hook and its Python tests stay (requirements §5 item 8).
- Milestones are engineering stages, not dates; one backlog task is one pull request.
- Benchmarks compare durable mode with SQLite `WAL + synchronous=FULL` (requirements §5 item 7).
