# ADR-0011: Indexes and constraints under optimistic transactions — index entries as versioned rows, constraints checked at the statement and again at commit

**Status:** Accepted (2026-12-24, the owner; M6-0). **Requirements:** FR-SQL-03, FR-TX-03, FR-TX-04, FR-TX-10, CON-08. **Spec:** §5.3, §7; builds on [ADR-0001](0001-concurrency-control.md) (validation), [ADR-0007](0007-sqlite-format-3-compatibility.md) (index b-trees in SQLite's format), [ADR-0008](0008-sqlite-api-equivalents-and-exclusive-transactions.md) (error codes).

## Context

M6 adds what Django's schemas need (roadmap M6-4, M6-5, M6-11): secondary indexes, UNIQUE, NOT NULL, CHECK, DEFAULT, COLLATE on a column, a PRIMARY KEY that is not the rowid, and foreign keys, which Django declares `DEFERRABLE INITIALLY DEFERRED`. Today tables with any of these are read-only for sqlio (compatibility matrix, "Tables SQLite wrote"), and a WHERE that is not on the rowid reads the whole table, so a concurrent write to any row of it makes the transaction conflict (ADR-0001, Consequences).

What exists: the storage reads and writes index b-trees in SQLite's format with SQLite's key comparison (M3-8b); the schema module parses CREATE INDEX and the PRIMARY KEY and UNIQUE terms of a table (`schemadef::IndexSchema`, `TableSchema::automatic_indexes`); rows live in versioned tables (`VersionedTable`) keyed by byte strings, over a durable base, with point reads, scans and their validation (ADR-0001 steps 1–3). ADR-0001 step 3 already says that from M6 every unique index entry a transaction inserts gets the absent-key check, and foreign-key parent lookups are recorded as point reads. This ADR settles how.

Constraints a single statement can check alone (NOT NULL, CHECK, DEFAULT, a column's collation) involve no other transaction. Uniqueness and foreign keys do: two transactions can each see a key free, or a parent present, at their snapshots and both commit.

## Options considered

**A. Index entries as rows of their own versioned table.** Each index is a `VersionedTable` whose key is an order-preserving byte encoding of (the index's columns, rowid) and whose base is the index's b-tree. A write to a row stages the matching index writes in the same transaction; they are installed with the row, at the same commit timestamp. Reads through the index are point reads and scans of that table, validated like any other (ADR-0001 steps 1–2). Uniqueness is an absent-range check over the key without the rowid; foreign keys are reads of the parent's key and of the child's index.

**B. Indexes kept only in the durable b-trees, updated at checkpoint, with reads through the index filtered against the versioned rows.** Less memory, but a read through the index is not a versioned read: it cannot be validated by itself, so every read would still have to be validated as a full-table scan (no fewer conflicts), and uniqueness would need a separate mechanism.

**C. Locks for constraints (a unique-key lock table, parent locks) beside optimistic validation.** Gives SQLite-like immediate failures, but brings lock waits and deadlocks into an engine whose writers never wait for each other (ADR-0001), and a second concurrency mechanism to prove correct.

## Decision

Option A.

### Index entries

- Every index of a table — CREATE INDEX, and the automatic indexes of a PRIMARY KEY that is not the rowid and of each UNIQUE — is a versioned table of index entries, one per row. The base is the index b-tree (`sqlite_autoindex_<table>_<n>` for automatic ones, as SQLite names them), so files stay what SQLite expects.
- **The key** is a byte string whose `memcmp` order is the index's order in SQLite: each column under its collation (BINARY, NOCASE, RTRIM) and direction, values compared across storage classes as SQLite compares them (NULL, then numbers, text, blobs; integers and reals by value), a DESC column in the reverse of that order (so its NULLs come last), then the rowid. The encoding is defined in the format spec (M6-5) and checked against SQLite's index order by property tests on random keys. The entry's value is the SQLite index record, which the b-tree stores.
- **Writes:** an INSERT stages an entry in every index; a DELETE stages a tombstone for each; an UPDATE that changes an indexed column, or the rowid (part of every key), stages the old entry's tombstone and the new entry. These are part of the transaction's write set and are installed at its commit timestamp with the row, so a reader never sees a row without its entries or the reverse.
- **Index tables in the engine:** each gets its own table id, as durable tables do (automatic ids, M3-1), and takes part in validation, installation and the base writes of a commit like any table, in the same lock order (ADR-0001, Synchronisation: table latches in ascending table id).
- **The set of indexes is part of what a write relies on.** A statement that writes a table records, as a point read, the table's catalog entry, and CREATE INDEX and DROP INDEX write that entry (as well as the index's own). So a transaction whose snapshot predates a committed CREATE INDEX, and which therefore staged no entries for it, fails with `CONFLICT` at its commit instead of leaving the new index without its rows; DROP INDEX likewise conflicts with writers that staged entries for the dropped index.
- **Reads:** the planner may answer a WHERE through an index (equality and ranges on its leading columns, IN lists). The index range read is a scan of the index table, recorded in the scan set; each row it leads to is a point read of the table. Validation (ADR-0001) then re-checks exactly that range and those rows, so a transaction conflicts with writes inside the range it used, not with every write to the table.
- **Cursors open at commit** (ADR-0001, Statements and cursors): for a statement reading through an index, the extension to the range it has not read yet covers both the index range and the rows it leads to: the commit reads the remaining index entries and the rows they point to, records each row as a point read (validated in step 1) and freezes those row versions with the transaction's own writes, so a value-only change to an unread row (one that changes no index entry) makes the commit conflict, and the rows the cursor returns after commit are the state at the transaction's commit timestamp.
- **Building an index** (CREATE INDEX, or a rebuild by ALTER) reads the whole table and records that as a full-table scan, as ADR-0001 already states, so a write committed meanwhile makes the DDL conflict rather than leave the index without a row; DDL that keeps conflicting is retried as an exclusive transaction (ADR-0008).
- Expression indexes and partial indexes (`WHERE`) are not supported in M6: a file with them stays read-only, as the compatibility matrix lists today (tables with plain indexes, today refused for writes, become writable).

### Uniqueness

- A UNIQUE index (and a PRIMARY KEY that is not the rowid) follows ADR-0001's insert rule for every key it gets, over the key without the rowid (the *unique key*):
  - **At the statement:** the unique key is checked against the snapshot plus own writes *and* against the newest accepted entries. If a live entry with that unique key and another rowid exists in either, the statement fails with `CONSTRAINT` (`SQLITE_CONSTRAINT_UNIQUE` or `_PRIMARYKEY`), as in SQLite, and the live entry it failed on (its key and CTS) is recorded as a read, validated in step 1, so a transaction that acts on the key's existence (Django's `get_or_create`, `INSERT OR IGNORE`, upsert) conflicts if a concurrent commit removes it. Otherwise the unique key is recorded as an absent range: every entry with that unique key, whatever its rowid, except the rowids of the transaction's own writes.
  - **At commit:** the absent ranges are validated in step 3, as ADR-0001's absent-key check for inserts: an entry with that unique key that another transaction committed since the snapshot and that is live fails the commit with `CONSTRAINT`; a tombstone counts as absent; anything else changed in the range is `CONFLICT` (step 4's rule). The checks are taken from the transaction's final write set: a unique key whose insert a `ROLLBACK TO` took back is no longer checked as an insert, and reads recorded before the savepoint that stay in the read set are classified `CONFLICT`, never `CONSTRAINT`.
- A key with a NULL in any column is not checked: SQLite allows any number of them.
- A lost race therefore surfaces as `IntegrityError` at commit, as ADR-0001 already does for rowids and the compatibility matrix documents; SQLite, with one writer, would have failed the second statement instead. A key taken and freed again by others before the commit (another transaction inserts it and a third deletes it, both committed) leaves only a tombstone, so the commit succeeds: serializable, as the key is free at the commit point.

### Statement-level constraints

- NOT NULL, CHECK, DEFAULT and a column's COLLATE are applied when the statement runs, as SQLite applies them (`sqlite3GenerateConstraintChecks`), with SQLite's error codes (`SQLITE_CONSTRAINT_NOTNULL`, `_CHECK`). They read nothing outside the row, so they add nothing to validation.
- The conflict clause of a constraint (`ON CONFLICT REPLACE`, `IGNORE`, ...) and `INSERT OR ...` come with upsert (M6-10), each a statement-level decision whose effects (a replaced row) are ordinary writes and reads.

### Foreign keys

- Enforced only while `PRAGMA foreign_keys` is on for the connection, as in SQLite (off by default; Django turns it on). As in SQLite, setting it inside a transaction does nothing and reading it back shows the unchanged value: Django's schema editor turns foreign keys off before its transaction and checks that it worked by reading the PRAGMA (`disable_constraint_checking`).
- **A child row written** (insert, or an update of its key) looks up its parent's key — the rowid, or the parent's unique index — as a point read or an absent-range read, recorded in the read set. **A parent row deleted or its key changed** looks up its children through an index on the child's columns if there is one, otherwise through a scan of the child table, recorded likewise; `ON DELETE` / `ON UPDATE` actions (CASCADE, SET NULL, SET DEFAULT, RESTRICT) are writes and reads of the same transaction.
- **Immediate** constraints are checked at the end of each statement: a violation fails the statement (`SQLITE_CONSTRAINT_FOREIGNKEY`), its effects taken back.
- **Deferred** constraints (`DEFERRABLE INITIALLY DEFERRED`) are checked when the transaction ends, by looking again rather than by SQLite's running count (`nDeferredCons`): the transaction keeps the set of child rows it wrote and of parent keys it deleted or changed while foreign keys were on, and at `COMMIT`, before the critical section, re-checks each against its snapshot plus own writes, recording every lookup in the read set. If all hold, the commit proceeds and validation makes the result serializable. If any fails, the reads of the failing checks are validated first, inside the critical section without taking a commit timestamp (as a read-only transaction that observed newer state is, ADR-0001): if one is stale, the commit fails with `CONFLICT` (a concurrent commit may have fixed it; the transaction is rolled back and is retried); otherwise it fails with `SQLITE_CONSTRAINT_FOREIGNKEY` and the transaction stays active, as in SQLite (`OP_AutoCommit` refuses before ending it). A deferred violation in autocommit fails the statement at its end and takes it back, as SQLite's `sqlite3VdbeHalt` does; `RELEASE` of the outermost savepoint checks them like `COMMIT` and, on a violation, leaves the transaction active, as SQLite.
- Because every lookup is in the read set, validation catches a concurrent commit that removed a parent the transaction relied on, or added a child to a parent it deleted: the commit fails with `CONFLICT`, and the retry sees the new state and reports the violation. Committed histories stay serializable (ADR-0001's argument applies unchanged: each lookup is a read validated at the commit point).
- `PRAGMA foreign_key_check` reads as SQLite's does, at the statement's snapshot.

### Savepoints

Index entries are part of the write set, so `ROLLBACK TO` (M6-6) takes them back with the rows; the reads recorded before a savepoint stay in the read set after `ROLLBACK TO`, which is stricter than needed and never wrong (a failure of such a read is `CONFLICT`, see Uniqueness), and the uniqueness checks at commit come from the final write set.

## Consequences

- Tables SQLite wrote with indexes, UNIQUE, NOT NULL, CHECK, DEFAULT or a collation become writable (the matrix's "Tables SQLite wrote" row narrows to expression and partial indexes, and to what stays unsupported).
- Reads through an index conflict only with writes in the range they used: writers to different keys of one indexed table commit concurrently, where today a non-rowid WHERE conflicts with any write to the table.
- Every write to a table with *k* indexes stages *k* more entries and installs them under the commit mutex; commits of heavily indexed tables cost more, and the cost is measured (M7).
- A lost uniqueness race, and a parent removed by a concurrent commit, are reported at commit, not at the statement: `IntegrityError` or `CONFLICT` from `COMMIT`. Applications already retry `SQLITE_BUSY_SNAPSHOT` (ADR-0008); Django's retry helper (ADR-0012) covers the conflict, and an `IntegrityError` at commit is what Django raises for a duplicate anyway.
- Memory: index entries are versioned like rows, and the long-reader limits count them (ADR-0001, Long-running readers).
- The key encoding is a second definition of SQLite's index order beside the b-tree's comparison; property tests keep them equal.

## Verification

- Property tests: for random rows, the encoded keys sort as SQLite's index b-tree orders them, for every collation and direction (against the pinned SQLite).
- Differential tests against SQLite: every constraint's statement-time behaviour and error code; indexes created, used and dropped; files with indexes written by sqlio pass SQLite's `PRAGMA integrity_check`, and sqlio reads SQLite's.
- Deterministic interleaving tests (ADR-0001's harness):
  - two inserts of one unique key: the loser gets `CONSTRAINT` at commit;
  - T inserts unique key k; U inserts k and commits; V deletes U's row and commits; T commits (k is free at T's commit point);
  - T's insert of unique key k fails at the statement on U's row; V deletes that row and commits; T, having acted on k's existence, gets `CONFLICT` at commit (write skew through a failed insert);
  - writers to different keys of one indexed table do not conflict; a range read through an index conflicts with an insert into that range and not with one outside it;
  - T writes table t; X commits CREATE INDEX on t (and CREATE UNIQUE INDEX); T gets `CONFLICT` at commit, and the index holds every row;
  - a cursor open on an index range at commit, with a value-only update of an unread row committed meanwhile: the commit conflicts;
  - a child inserted while its parent is deleted concurrently: one of them fails;
  - a deferred foreign key satisfied before commit; one violated at commit with the parent committed by another transaction after the snapshot (`CONFLICT`, then the retry commits); one violated for good (`SQLITE_CONSTRAINT_FOREIGNKEY`, the transaction still active);
  - a unique insert taken back by `ROLLBACK TO`, with the same key committed by another transaction: the commit does not fail with `CONSTRAINT`.
- The history checker extended with indexes and constraints: replayed in commit order against the reference model, every read and constraint outcome equal.
- Savepoints: entries rolled back with their rows.

## Revisit when

- Commits of indexed tables spend a large share of the commit mutex installing entries (M7 measurements): install entries outside the critical section, or split validation by table.
- Expression or partial indexes are needed (Django `Index(expressions)` / `condition`): extend the encoding and the planner.
- Lost uniqueness races at commit are frequent enough in real workloads that statement-time locking of unique keys pays for its waits.
