# ADR-0002: Storage progression — in-memory ordered store first, paged MVCC B+Tree with redo-only WAL next

**Status:** Accepted (2026-12-18, project owner, M0 review). The M3 parts must be re-confirmed, with a file format spec, before persistence coding starts. The on-disk format is now SQLite format 3 with SQLite's WAL format ([ADR-0007](0007-sqlite-format-3-compatibility.md), 2026-12-19); the storage design below (latest version on disk, old versions in memory, redo-only WAL with page images) is unchanged and fits that format. **Requirements:** FR-TX-02, FR-DUR-01…07. **Spec:** §6.

## Context

The specification asks for a simple correct ordered key-value engine first, then a page-based B+Tree (§6.1), and for a redo-only WAL with no-steal or a justified alternative (§6.2). Concurrency control ([ADR-0001](0001-concurrency-control.md)) stages writes privately until commit, which fits no-steal naturally: uncommitted data never reaches shared structures, let alone disk.

## Options considered

**Where versions live (M3):**

1. *Version chains inside B+Tree leaf records* (newest version inline, older ones chained in the same page or overflow pages). Point reads of the latest version are cheap; pages churn with updates; GC rewrites leaves.
2. *Latest version in the B+Tree, older versions in a separate in-memory version store* (similar to InnoDB undo or Hekaton-style in-memory chains). The file holds only committed latest state, which keeps the file format and recovery simple; old versions are needed only while snapshots that can see them are alive, and those cannot survive a restart anyway.
3. *Append-only / log-structured storage.* Simple writes, but needs compaction and makes in-place B+Tree index maintenance and checkpoints different from the specification's direction.

**Persistence protocol:**

- *Redo-only WAL, no-steal* — pages are written to the main file only at checkpoint and only with committed data. Recovery replays committed WAL records; no undo.
- *ARIES-style steal/no-force with undo* — allows writing dirty uncommitted pages, which our design never produces. More complexity for no benefit.

## Decision

- **M1:** an in-memory ordered key-value map per table (`std::map` behind a short reader/writer latch), plus a trivially simple reference model used by property tests. No persistence.
- **M2:** add version chains per key in memory (newest first, each with its commit timestamp or tombstone), as ADR-0001 needs.
- **M3:** option 2 — the B+Tree pages on disk hold the latest committed version; old versions needed by active snapshots stay in an in-memory version store. Redo-only WAL with no-steal. Torn pages are handled with full-page images in the WAL for the first change of each page after a checkpoint. Page size 4 KiB, to be confirmed by measurement before the format is frozen.
- **Before M3 coding:** write `docs/file_format/spec.md` and get owner approval (spec §13). Since ADR-0007 it describes the supported subset of SQLite format 3 and SQLite's WAL format as implemented (header, page types, cells and records, overflow, freelist, WAL frames and checksums, commit frames, checkpoint, hot-journal rollback, locking), not an own format.

## Consequences

- M1 and M2 can be built and tested without any file I/O, so concurrency correctness is proven before durability adds failure modes.
- Moving from M2 to M3 replaces the in-memory map with a B+Tree behind the same table interface; ADR-0001's commit protocol keeps its shape and gains the WAL step.
- Option 2 means a restart drops all old versions, which is correct because no snapshot survives a restart.
- Very long readers keep old versions in memory; the `SNAPSHOT_TOO_OLD` limit from ADR-0001 bounds that memory (NFR-SEC-02).

## Revisit when

- M8 (multi-process): an in-memory version store cannot serve snapshots of other processes. Before freezing the M3 format, check that it does not rule out a shared or on-disk version store later (spec §5.5).
- Measurements show version-store memory or GC cost dominating under realistic long readers.
- An LSM tree instead of B-trees (as SQLite4 tried, and dropped): only if the M7 benchmarks show that writing the base b-trees limits throughput. Even then, first try what keeps SQLite format 3 (ADR-0007), such as writing bases in batches less often than commits or at checkpoints; an LSM file would no longer open in SQLite. (Owner, 2026-12-20.)
