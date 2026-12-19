# ADR-0007: On-disk compatibility with SQLite format 3 — open and write files that SQLite 3 created

**Status:** Accepted (2026-12-19, project owner). Supersedes owner decision D3 ("own file format; logical import/export from SQLite in M9") and the M3 file-format part of [ADR-0002](0002-storage-progression.md). **Requirements:** CON-08 (rewritten), FR-FMT-01…06, FR-DUR-01…07. **Spec:** §1.1, §6.1.

## Context

The project makes SQLite-style embedded storage multi-threaded. The owner decided that it must work on the files people already have: databases created by SQLite 3 open in sqlite-mt and can be read and written, and files sqlite-mt writes stay ordinary SQLite 3 databases. M0 had chosen an own format with a logical import/export tool (D3, CON-08) and listed SQLite on-disk compatibility as out of scope; this ADR reverses that before any persistence code exists (M3 has not started).

SQLite has used one file format, "SQLite format 3", since version 3.0.0 (2004); it is documented publicly (the database file format and WAL format pages of sqlite.org) and every SQLite 3.x reads it. The SQLite 2 format is obsolete and is not a target.

ADR-0002 already keeps only the latest committed version of each row on disk and the older versions needed by open snapshots in memory. Multi-version concurrency therefore lives in memory, and the file can be exactly a SQLite format 3 file.

## Options considered

1. **Own format plus import/export (the M0 decision).** Full freedom in the layout and simpler recovery, but every existing SQLite file has to be converted, and files cannot be shared with SQLite tools.
2. **SQLite format 3 on disk, own journal.** Compatible while the database is closed and checkpointed, but after a crash SQLite cannot read our journal and would show a state without the last commits until sqlite-mt opens the file again.
3. **SQLite format 3 on disk with SQLite's own WAL format — chosen.** sqlite-mt and SQLite 3 recover the same committed state after a crash, and SQLite tools (`sqlite3`, `PRAGMA integrity_check`, DB browsers) work on our files.

Simultaneous access by sqlite-mt and a SQLite process to the same file was considered and deferred: it needs SQLite's shared-memory WAL index and locking protocol, and SQLite writers would still serialize with ours. Until M8, access is one engine at a time.

## Decision

- **Database file:** SQLite format 3 — the 100-byte header, B-tree pages (table and index, interior and leaf), cell and record format, overflow pages, freelist, and the schema in `sqlite_schema`. Files sqlite-mt creates use schema format 4, UTF-8 text, and the default page size (4096, as ADR-0002 planned).
- **Journal:** SQLite's WAL format (`<db>-wal`: header and frames with salts and cumulative checksums; a frame with a non-zero database size ends a commit). Commits from our concurrent transactions are appended in CTS order inside the commit critical section, and group commit fits the format. When sqlite-mt opens a file that has a hot rollback journal (`<db>-journal`) left by a crashed SQLite in rollback mode, it rolls it back first, as SQLite would. Files that sqlite-mt writes are switched to WAL mode (header bytes 18–19 = 2).
- **One engine at a time:** while sqlite-mt has a database open it holds SQLite's own locks on the file (the byte-range locks of SQLite's locking protocol on Windows and POSIX), so a SQLite process trying to open it gets `SQLITE_BUSY` instead of corrupting it; before and after, any SQLite 3 opens the file. Shared access with SQLite processes is decided with M8.
- **Unsupported content:** a file that uses anything outside the supported subset (for example triggers, `WITHOUT ROWID` tables, virtual tables such as FTS, expression or partial indexes, UTF-16 text, auto-vacuum pointer maps or reserved bytes per page, until each is supported) opens **read-only**, and writes fail with a clear `UNSUPPORTED` error. The supported subset is listed in `docs/compatibility/matrix.md` and grows over time.
- **Exactness:** anything that decides bytes on disk follows SQLite: record serial types, integer and real encoding, text comparison for index order (BINARY, NOCASE, RTRIM collations), and the order of index keys. Files we write must pass SQLite's `PRAGMA integrity_check`.
- **Row ids:** the format has no place for our persisted per-table counter, so after a file is opened the counter starts at `max(rowid) + 1` (and at the `sqlite_sequence` value for `AUTOINCREMENT` tables), as in SQLite. Within one open engine, ids still come from the counter outside validation (requirements §5 item 3).
- **Independence:** sqlite-mt is still an independent implementation. It does not contain or run SQLite code; SQLite is used only as a test oracle (D2), now also for files.
- **Before M3 coding:** `docs/file_format/spec.md` describes the supported subset of SQLite format 3 and the WAL format as we implement them (with references to the sqlite.org documents), and is approved by the owner.

## Consequences

- Existing SQLite databases are usable without conversion; the M9 import/export tool is no longer needed.
- Working with the tables of an existing file needs the schema, which SQLite stores as SQL text: full use comes with the SQL front end (M4), which must parse `CREATE TABLE` and `CREATE INDEX` statements of real files. M3 provides the storage layer (pages, B-trees, records, WAL, recovery) and tests it on files created by SQLite.
- The layout is fixed by SQLite: no own per-page checksums in the main file (WAL frames have checksums), page-level structures as SQLite defines them, and our persisted rowid counter is dropped (see above).
- Correctness can be checked against SQLite itself: files written by sqlite-mt are opened and checked by a pinned SQLite in tests, and files written by SQLite are opened by sqlite-mt.
- Multi-process work (M8) has to coexist with SQLite's protocol or keep excluding SQLite processes; that choice is made then.

## Verification

- Round trips in CI against a pinned SQLite 3 (test-only dependency): databases created by SQLite (several page sizes, overflow records, freelists, indexes) are read by sqlite-mt with identical content; databases written by sqlite-mt pass `PRAGMA integrity_check` and read back identically in SQLite.
- Crash tests: after a crash of sqlite-mt at any point, SQLite and sqlite-mt recover the same committed state from the WAL; a hot rollback journal left by SQLite is rolled back by sqlite-mt.
- A SQLite process cannot open a file sqlite-mt holds (`SQLITE_BUSY`).
- Files with unsupported content open read-only, and writes fail with `UNSUPPORTED`.

## Revisit when

- Simultaneous access with SQLite processes is required (M8).
- A needed feature cannot be represented in SQLite format 3 (it would need a compatible extension or a separate file).
- SQLite changes its file or WAL format in a way that matters (it has kept format 3 backward compatible since 2004).
