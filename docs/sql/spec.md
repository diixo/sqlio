# SQL: the subset of M4

**Status:** Accepted (2026-12-20, project owner; M4-1, after two rounds of review against SQLite 3.55.0's source). **Requirements:** FR-SQL-01, FR-SQL-02, FR-SQL-04, FR-SQL-05, FR-TX-09. **Decisions:** [ADR-0001](../adr/0001-concurrency-control.md) (transactions, DDL), [ADR-0003](../adr/0003-sql-front-end-and-execution.md) (own parser, iterator executor), [ADR-0008](../adr/0008-sqlite-api-equivalents-and-exclusive-transactions.md) (API equivalents, exclusive transactions, result codes), [ADR-0010](../adr/0010-c-abi-form.md) (the C ABI).

The authority for every behaviour below is SQLite 3.55.0, the version pinned for the tests, read in its source (`src/...` files of the source tree; functions are named so the place can be found). sqlite.org's pages are cited where they explain a rule: [lang](https://www.sqlite.org/lang.html), [lang_expr](https://www.sqlite.org/lang_expr.html), [datatype3](https://www.sqlite.org/datatype3.html), [lang_corefunc](https://www.sqlite.org/lang_corefunc.html), [limits](https://www.sqlite.org/limits.html). Where a page and the source disagree, the source wins. Every rule is checked by differential tests (M4-2, M4-11): the same statement on both engines must give the same values, the same types, the same order where ORDER BY fixes it, and an error of the same class. §9 lists what the tests do not compare, because it differs by design.

Anything outside this subset fails with `UNSUPPORTED` and a message naming the construct (FR-SQL-04). Nothing is approximated: a statement either runs as SQLite runs it or is refused.

## 1. Text and tokens (tokenizer in `src/tokenize.c`, grammar in `src/parse.y`)

- SQL text is UTF-8. **Length:** if the caller passes a length that does not include a terminating NUL, the whole buffer must fit `Limits::max_sql_length` (default 1,000,000,000 bytes, as SQLite); otherwise the first statement, leading spaces and comments included, must fit. Both are `LIMIT_EXCEEDED` (`SQLITE_TOOBIG`), as in SQLite.
- Keywords are case-insensitive. A keyword is accepted as a name exactly where SQLite's fallback rules accept it (`%fallback ID` in `parse.y`); other keywords are refused as names.
- **Names:** plain (letters, digits, `_`, `$` not first, and bytes ≥ 0x80), or quoted with `"..."` or `` `...` `` (the quote doubled inside), or `[...]` (ends at the first `]`; no doubling). A single-quoted string is also accepted as a name where the grammar allows (`nm ::= STRING`). Names compare case-insensitively for ASCII letters only.
- **Double-quoted strings are names only** (SQLite built with `SQLITE_DQS=0`, as the test oracle is): `"abc"` that names no column is an error, not the string `'abc'`.
- **String literals:** `'...'` with `''` for a quote. **BLOB literals:** `X'...'` with an even number of hex digits.
- **Numbers:** decimal integers become REAL when they do not fit 64 bits; reals with a point and/or exponent; hexadecimal `0x...` read as a two's-complement 64-bit integer, an error ("hex literal too big") with more than 16 significant digits, and `-0x8000000000000000` is an error too. `_` between digits is a digit separator (`1_000`, `0xFF_FF`). A number followed directly by letters (`123abc`) is an unrecognized token.
- **Comments:** `-- ...` to the end of the line; `/* ... */`, an unterminated one ending at the end of the text, except that `/*` as the last two characters of the text is the operator `/` followed by `*`.
- **Parameters:** `?` (the next number), `?NNN` (1 to `Limits::max_bind_parameters`; outside it, `SQLITE_ERROR`, "variable number must be between ?1 and the limit", where SQLite names the limit), and since M5-5 the named `:name`, `@name`, `$name` (with Tcl's `::` and `(...)` suffixes) and `#name` where `#` is not followed by a digit (`#NNN` is a syntax error, as outside SQLite's nested parses), numbered as `sqlite3ExprAssignVarNumber` does: a name takes the number of its earlier appearance, else the next one; `?NNN` names its number `"?NNN"` when it had no name; a number keeps its first name. `sqlio_bind_parameter_name` and `_index` give these names and numbers as SQLite does.
- A text holds statements separated by `;`. Preparing returns the first one and the rest of the text after its `;` (the prepare tail, ADR-0008); empty statements are skipped; a text with no statement gives OK and no statement.

## 2. Statements

### 2.1 CREATE TABLE ([lang_createtable](https://www.sqlite.org/lang_createtable.html), `src/build.c`)

`CREATE TABLE [IF NOT EXISTS] name ( column-def [, column-def]* [, table-constraint]* )`

- **Columns:** `name [type-name] [column-constraint]*`. The type name is the text from its first to its last word as written (inner spaces and comments included), dequoted; it may end in `(n)` or `(n, m)` with signed or decimal numbers. It gives the column's affinity (§3.2). At most `SQLITE_MAX_COLUMN` = 2000 columns (`SQLITE_ERROR`, "too many columns"); a name used twice is an error.
- **The only constraint in M4 is a PRIMARY KEY that makes a column the rowid** (`sqlite3AddPrimaryKey`). Exactly these forms, on a column whose type name is `INTEGER` (any case, also quoted as `"INTEGER"`):
  - the column constraint `PRIMARY KEY` or `PRIMARY KEY ASC` (`PRIMARY KEY DESC` as a column constraint does *not* make the rowid in SQLite: `UNSUPPORTED`, since such a key needs an index);
  - the table constraint `PRIMARY KEY (x)` with one column `x` (a name, also single-quoted), optionally with `ASC`, `DESC` (here it *does* make the rowid) or `COLLATE name`; `NULLS FIRST`/`LAST` there is an error;
  - `AUTOINCREMENT`: after `PRIMARY KEY [ASC]` in the column form, and inside the parentheses in the table form (`PRIMARY KEY (x AUTOINCREMENT)`; `PRIMARY KEY (x) AUTOINCREMENT` is a syntax error). It is an error on any other key. The first AUTOINCREMENT table of a database creates `sqlite_sequence` with SQLite's exact text `CREATE TABLE sqlite_sequence(name,seq)`.
  Any other PRIMARY KEY needs an index, written in transactions only from M6: `UNSUPPORTED`.
- `UNIQUE`, `NOT NULL`, `CHECK`, `DEFAULT`, `COLLATE` on a column, `REFERENCES`, `GENERATED`, `CONSTRAINT name` and conflict clauses: `UNSUPPORTED` until M6 (FR-SQL-03).
- `TEMP`/`TEMPORARY`, a schema name other than `main`, `AS SELECT`, `WITHOUT ROWID`, `STRICT`: `UNSUPPORTED`.
- **Stored text** (in `sqlite_schema.sql`, `sqlite3EndTable`): `CREATE TABLE ` followed by the source text from the table name token (as written, quotes kept, a `main.` prefix dropped) through the closing `)`. Everything before the name is normalised (keyword case, `IF NOT EXISTS`, spacing, comments) and anything after the `)` is not kept.
- A name starting with `sqlite_` is refused. A name already used by a table is an error unless `IF NOT EXISTS` (which then does nothing); a name used by an index is always an error ("there is already an index named ...").

### 2.2 DROP TABLE ([lang_droptable](https://www.sqlite.org/lang_droptable.html))

`DROP TABLE [IF EXISTS] name`. Its rows and pages are freed at commit; an AUTOINCREMENT table's row in `sqlite_sequence` is deleted, as SQLite deletes it. `sqlite_schema` and `sqlite_sequence` cannot be dropped (`tableMayNotBeDropped`; `DROP TABLE IF EXISTS sqlite_sequence` without one does nothing, as in SQLite). A table with indexes is `UNSUPPORTED` until M6 (SQLite would drop the indexes with it), and so is any DROP in a database with `sqlite_stat1`…`sqlite_stat4` tables (SQLite deletes the table's statistics with it, `sqlite3ClearStatTables`). `CREATE TABLE IF NOT EXISTS` on an existing table does nothing whatever the rest of its text, and an existing name is an error before any check of the columns, as in `sqlite3StartTable`. Files with views or triggers are read-only for sqlio (file format spec §8), so every write to them, DROP included, is `SQLITE_READONLY`.

### 2.3 INSERT ([lang_insert](https://www.sqlite.org/lang_insert.html), `src/insert.c`)

`INSERT INTO name [( column [, column]* )] { VALUES ( expr [, expr]* ) [, ( ... )]* | select-stmt | DEFAULT VALUES }`

- **Matching values to columns:** without a column list, the values match every declared column in order and their number must equal the number of columns ("table t has N columns but M values were supplied"); with a list, its length must equal the number of values ("N values for M columns"). The list may name `rowid`, `oid` or `_rowid_` (unless a declared column has that name, §5). An ordinary column listed twice uses its first place; for the rowid (the INTEGER PRIMARY KEY or a rowid name, also mixed, as in `(id, rowid)`) the last place wins. All rows of a VALUES list must have the same length.
- Columns left out get NULL (there are no DEFAULT clauses in M4). Each value is converted by the column's affinity (§3.3).
- **The rowid:** a value for the INTEGER PRIMARY KEY or the rowid must be an integer after INTEGER affinity, or NULL for a new rowid; anything else is `datatype mismatch` (`SQLITE_MISMATCH`). An existing rowid is a constraint error: `SQLITE_CONSTRAINT_PRIMARYKEY` if the table has an INTEGER PRIMARY KEY, else `SQLITE_CONSTRAINT_ROWID` (`sqlite3RowidConstraint`). New rowids: §9.
- A table with indexes (SQLite's files may have them, `sqlite_autoindex_*` included) is `UNSUPPORTED` for INSERT, UPDATE and DELETE until M6; `sqlite_schema` (`sqlite_master`) cannot be written (`SQLITE_ERROR`, "table sqlite_master may not be modified"); writes to `sqlite_sequence` and the `sqlite_stat` tables, which SQLite allows, are `UNSUPPORTED` until M6.
- Tables SQLite created may have constraints a new table cannot (§2.1): INSERT and UPDATE of a table with `NOT NULL` (other than on the INTEGER PRIMARY KEY) or `CHECK`, and an INSERT that leaves out a column with a `DEFAULT`, are `UNSUPPORTED` until M6, which enforces them; a table with generated columns is `UNSUPPORTED` for every statement. DELETE needs none of this.
- `OR REPLACE`/`OR IGNORE`/other conflict clauses, `REPLACE INTO`, upsert (`ON CONFLICT`), `RETURNING`, `WITH`: `UNSUPPORTED`.

### 2.4 SELECT ([lang_select](https://www.sqlite.org/lang_select.html), `src/select.c`, `src/resolve.c`)

`SELECT [ALL] result-column [, result-column]* [FROM name [[AS] alias]] [WHERE expr] [ORDER BY ordering-term [, ordering-term]*] [LIMIT expr [{OFFSET | ,} expr]]`

- **Result columns:** `*`, `name.*` or `expr [[AS] alias]`. `*` lists the declared columns in order; the rowid is not included unless named. Without FROM, the expressions are evaluated once (`SELECT 1 + 1`).
- **Tables:** one table only. Besides user tables, `sqlite_schema` (also `sqlite_master`) can be read, from the catalog as the transaction sees it (its own DDL included; a table it created has root page 0 until commit); its rowids are not kept, so naming them is `UNSUPPORTED`; `sqlite_sequence` and the `sqlite_stat` tables are `UNSUPPORTED` until M6.
- **Not in M4:** joins, subqueries, compound selects (`UNION`, ...), `DISTINCT`, `GROUP BY`, `HAVING`, aggregate and window functions, `WITH`, `VALUES` as a select, `INDEXED BY`/`NOT INDEXED`, table-valued functions: `UNSUPPORTED`.
- **Names in WHERE and ORDER BY** (`lookupName`): a name is first a column of the table, then the rowid (`rowid`, `oid`, `_rowid_`), then a result alias (SQLite allows aliases in WHERE this way), and only then `TRUE` or `FALSE` (§3.8). In ORDER BY an alias matches first, before a column of the same name; then an integer constant (also `+k` or `-k`) that fits 32 bits means the k-th result column and is an error outside 1…N ("1st ORDER BY term out of range"); larger integer literals are ordinary constants.
- `ordering-term`: `expr [COLLATE name] [ASC | DESC] [NULLS {FIRST | LAST}]`. NULLs sort first in ascending order, last in descending, unless `NULLS` says otherwise. Without ORDER BY the order of rows is undefined; the tests compare such results as multisets.
- **LIMIT and OFFSET** (`computeLimitRegisters`): `LIMIT n OFFSET m` and `LIMIT m, n` (offset first in the comma form); the values must be integers after NUMERIC affinity, else `datatype mismatch`; a negative limit means none; a negative offset counts as 0.
- **Column names** (`generateColumnNames`): the alias if there is one; for a column reference (also `t.col`), the column's declared name; for the rowid (`rowid`, `oid`, `_rowid_`), the INTEGER PRIMARY KEY's name if the table has one, else `rowid`; for other expressions, their text as written from the expression to the next token, with surrounding spaces trimmed (so a comment after it is kept: `SELECT 1+1 /*c*/ FROM t` names the column `1+1 /*c*/`).

### 2.5 UPDATE and DELETE ([lang_update](https://www.sqlite.org/lang_update.html), [lang_delete](https://www.sqlite.org/lang_delete.html))

`UPDATE name SET column = expr [, column = expr]* [WHERE expr]` and `DELETE FROM name [WHERE expr]`.

- Every `SET` expression sees the row as it was before the update. A `SET` of the INTEGER PRIMARY KEY or of `rowid` moves the row: the new value must be an integer after INTEGER affinity (NULL or anything else is `datatype mismatch`; there is no new-rowid fallback as in INSERT), and a rowid held by another row is a constraint error (§2.3); keeping a row's own rowid (`SET id = id`) is not. As SQLite does when the rowid changes, the matching rowids are collected first and the rows are then updated one at a time in ascending rowid order, each looked up again; a moved row is never visited twice. So `UPDATE t SET id = id + 1` over ids 1 and 2 fails on the first row, while `SET id = id - 1` over ids 2 and 3 succeeds.
- `UPDATE ... FROM`, `ORDER BY`/`LIMIT` on UPDATE and DELETE, conflict clauses, `RETURNING`, `(a, b) = (...)`: `UNSUPPORTED`.

### 2.6 Statement atomicity (`sqlite3VdbeHalt`, `OE_Abort`)

A statement that fails with a constraint error, `datatype mismatch` or a function error (such as `abs` overflow) undoes all its own changes and only them: a multi-row INSERT that fails on its third row leaves none of its rows; the transaction stays active, with its earlier statements' changes, as SQLite's default conflict resolution (ABORT) does. An interrupt of a statement that writes rolls the whole transaction back, as SQLite does (`sqlite3VdbeHalt`). `SQLITE_TOOBIG`, `SQLITE_FULL` and `SQLITE_NOMEM` undo the statement only and keep the transaction; SQLite does so only when the statement uses a statement journal and otherwise rolls the transaction back (§9). In autocommit the statement's transaction is rolled back in every case.

### 2.7 Transactions ([lang_transaction](https://www.sqlite.org/lang_transaction.html))

`BEGIN [DEFERRED | IMMEDIATE | EXCLUSIVE] [TRANSACTION [name]]`, `COMMIT`/`END [TRANSACTION [name]]`, `ROLLBACK [TRANSACTION [name]]` (the name is accepted and ignored).

- `BEGIN` and `BEGIN DEFERRED` start a transaction whose snapshot is taken at `BEGIN` (ADR-0001; `txn_state` is READ from then, a documented difference). Its commit may get `CONFLICT`, reported as `SQLITE_BUSY_SNAPSHOT` (ADR-0008).
- `BEGIN IMMEDIATE` and `BEGIN EXCLUSIVE` start an exclusive transaction (ADR-0008, M4-9): `BEGIN` waits for the exclusive-writer token (BEGINs in arrival order, ahead of waiting commits) and for every accepted commit to be durable, then takes its snapshot; the transaction never conflicts; other transactions' commits with writes wait while it runs, and while an exclusive `BEGIN` waits (it goes first), until its commit is accepted (`BUSY_TIMEOUT` at the connection's timeout, `SQLITE_BUSY`, and then the transaction stays: `COMMIT` may run again); readers and read-only commits are not blocked; `txn_state` is WRITE from `BEGIN`. An autocommit `CREATE` or `DROP TABLE` that still conflicts after its retries runs once more as an exclusive transaction.
- A `SELECT` still reading when its transaction commits reads on, with the state at the commit point (ADR-0001 cursors; Python's `sqlite3` allows `commit()` before `fetchall()`); one whose transaction a `ROLLBACK` ends reads on from its snapshot, without the transaction's writes, unless the transaction changed the schema (a `CREATE` or `DROP` ran in it): then it fails with the `ABORT` status, reported as `SQLITE_ABORT_ROLLBACK`, and then runs again from the start, as SQLite's `sqlite3RollbackAll` trips only the cursors that write unless the schema changed (owner, 2026-12-24, M5-6, replacing the decision of 2026-12-21 that aborted every such SELECT). An interrupted write rolls the transaction back the same way (a pending SELECT then usually fails with `SQLITE_INTERRUPT`, the flag staying set while it runs, as in SQLite); after a failed `COMMIT`, which also rolls the transaction back, the SELECT fails with `SQLITE_ABORT_ROLLBACK` (§9).
- `changes()` and `total_changes()` count the rows of the last `INSERT`, `UPDATE` or `DELETE` (0 when it failed, as all its writes are taken back); `last_insert_rowid()` is the rowid of the last row an `INSERT` inserted, also in a statement that then failed; in autocommit, only the attempt that committed counts (ADR-0008). DDL leaves them unchanged.
- `BEGIN` inside a transaction, and `COMMIT` or `ROLLBACK` without one, are `SQLITE_ERROR`, as in SQLite.
- Outside `BEGIN`, each statement is its own transaction (autocommit), retried after a conflict as ADR-0001 allows.
- `SAVEPOINT`, `RELEASE`, `ROLLBACK TO`: `UNSUPPORTED` until M6.
- DDL inside a transaction is transactional (ADR-0001, D22): `CREATE TABLE` and `DROP TABLE` take effect at commit; a transaction that used a table conflicts with a concurrent commit that created, changed or dropped it. Two transactions creating one name: the later commit gets `CONFLICT`, and its retry then finds the table (an error, or nothing to do with `IF NOT EXISTS`). Dropping and creating a name in one transaction makes a new, empty table; the transaction's writes to a table made before it dropped it are discarded, and a commit with writes made after it (through a table reference kept from before) is refused.

### 2.8 Not in M4

`CREATE`/`DROP` `INDEX`, `VIEW`, `TRIGGER`; `ALTER TABLE`; `PRAGMA`; `ATTACH`/`DETACH`; `VACUUM`; `ANALYZE`; `REINDEX`; `EXPLAIN`: `UNSUPPORTED` (the roadmap gives their milestones).

## 3. Values ([datatype3](https://www.sqlite.org/datatype3.html))

### 3.1 Storage classes

NULL, INTEGER (signed 64-bit), REAL (IEEE 754 double, including ±Inf), TEXT (UTF-8; files in UTF-16 are read-only and their text is read as UTF-8, file format spec §8), BLOB. A TEXT or BLOB longer than `Limits::max_value_size` (`SQLITE_LIMIT_LENGTH`, set per connection) is `LIMIT_EXCEEDED` (`SQLITE_TOOBIG`), where SQLite's VDBE checks it (M4-13a): a bound value (which is then NULL); any value a statement makes or reads (a string literal, a column, `||`, a function's result, CAST), when it is made; every record SQLite makes (`OP_MakeRecord`, header included): the row an `INSERT` or `UPDATE` writes (after the rowid's uniqueness check), a sorter row (the ORDER BY keys, a sequence number when there is a LIMIT, and the result columns no key stands for), each value of an `IN` lookup (a list of more than two constants), and each row an `INSERT ... SELECT` from its own table reads first; a result column's name, at prepare (`sqlite3VdbeSetColName`); and a `CREATE TABLE` whose `sqlite_schema` row SQLite writes with a nested `UPDATE` text over the limit (`sqlite3NestedParse`; at prepare, and not for `IF NOT EXISTS` on a table that exists). A blob literal over the limit is NULL instead, as `OP_Blob` makes it. A column used only by `typeof()`, by `length()` when it is a blob, or by `IS [NOT] NULL` in a condition is not checked: SQLite does not load such a value from its overflow pages, where a value over the limit is once the limit is above a page's local payload. A NaN result becomes NULL. `-0.0` stays a REAL.

### 3.2 Column affinity (`sqlite3AffinityType`)

From the declared type name, in this order: contains `INT` → INTEGER; else contains `CHAR`, `CLOB` or `TEXT` → TEXT; else contains `BLOB`, or the column has no type at all → BLOB; else contains `REAL`, `FLOA` or `DOUB` → REAL; else NUMERIC. (For CAST, a type name with none of these words, even an empty one, gives NUMERIC.)

### 3.3 Conversion on store (`applyAffinity`, `applyNumericAffinity`)

- **TEXT affinity:** INTEGER and REAL become TEXT, rendered as in §3.7; NULL and BLOB stay.
- **NUMERIC and INTEGER affinity:** a TEXT that is a well-formed number (leading and trailing spaces allowed; `'inf'` is not one) becomes INTEGER if it is an integer that fits, or a real equal to an integer that fits (`'1.0'` → 1); otherwise REAL. A REAL equal to an integer that fits is stored as that INTEGER. Other TEXT, BLOB and NULL stay.
- **REAL affinity:** as NUMERIC, but the result is REAL; a REAL equal to an integer is stored as INTEGER on disk (SQLite's space saving) and reads back as REAL.
- **BLOB affinity:** nothing changes.

### 3.4 Comparison (`sqlite3CompareAffinity`, `sqlite3MemCompare`)

- **Affinity before comparing** (`=`, `<`, `BETWEEN`, ...): if one operand is a column with INTEGER, REAL or NUMERIC affinity and the other has TEXT, BLOB or no affinity, NUMERIC affinity is applied to the other; if one has TEXT affinity and the other none, TEXT affinity is applied to the other (datatype3 §4.2). Column references, `CAST` and the rowid (INTEGER) have affinity; `COLLATE` keeps its operand's affinity; other expressions have none.
- **Order across classes:** NULL < INTEGER and REAL (compared by value, exactly also when an integer is beyond 2^53) < TEXT < BLOB. BLOBs compare with `memcmp`, then by length.
- **Collations:** BINARY (bytes), NOCASE (ASCII letters folded) or RTRIM (trailing spaces ignored), named in any case; another name after `COLLATE` is `UNSUPPORTED` wherever it is written, except under the outermost `COLLATE` of an ORDER BY term that names a result column, which SQLite drops (`resolveAlias`) (SQLite reports `no such collation sequence` only where it compares or sorts with it; both refuse such a comparison). A comparison uses the left operand's `COLLATE` (anywhere inside it, `sqlite3ExprCollSeq`) if it has one, else the right one's, else the left operand's column collation, else the right one's, else BINARY (`sqlite3BinaryCompareCollSeq`): a column has the collation of its definition (BINARY unless a table SQLite created says otherwise), the rowid and the INTEGER PRIMARY KEY have none, and unary `+` and `CAST` keep their operand's collation while `+` drops its affinity (M4-6 binds these, `sql/binder`). The comparator is the one sqlio's index writer uses (M3-8b), checked against SQLite.
- `=`, `==`, `<>`, `!=`, `<`, `<=`, `>`, `>=` give NULL if either operand is NULL. `IS`, `IS NOT`, `IS DISTINCT FROM`, `IS NOT DISTINCT FROM` treat two NULLs as equal and give 0 or 1.
- **IN** (`exprINAffinity`, `sqlite3ExprCodeIN`): `x IN (list)` applies only the left operand's affinity (REAL as NUMERIC) to the comparisons and uses only the left operand's collation; a list of one constant without COLLATE is the same as `x = +c`; `x IN ()` is 0 and `x NOT IN ()` is 1, even when `x` is NULL; otherwise NULL if nothing matched and the list or `x` holds a NULL.

### 3.5 Arithmetic and other operators (`OP_Add` … `OP_ShiftRight` in `src/vdbe.c`)

- **Numbers from TEXT and BLOB, for `+ - * /`:** the longest numeric prefix, as a REAL if it has a point or exponent (`'12abc'` → 12, `'1e3'` → 1000.0, `'abc'` → 0; overflowing exponents → ±Inf; the text `inf`, with an optional sign and leading spaces and in any case, is ±Inf, while `'infinity'` or `'inf '` are 0). NULL makes the result NULL.
- Two INTEGERs give an INTEGER; an overflow of `+`, `-` or `*` gives the REAL result. `/` truncates toward zero; division or remainder by zero gives NULL; `INT64_MIN / -1` gives the REAL result; `x % -1` is `x % 1`. With a REAL operand, `+ - * /` work in double precision.
- **Integers from values** (`sqlite3VdbeIntValue`), used by `%` with a REAL operand, by `& | << >> ~` and by shift counts: TEXT by its integer prefix (`'1e3'` → 1), REAL truncated toward zero and saturated. So `'1e3' + 0` is 1000.0 but `'1e3' | 0` is 1. `%` with a REAL operand gives the REAL of the integer remainder.
- **Shifts:** by 64 or more give 0 (or -1 for a negative value shifted right); a negative count shifts the other way.
- `||` concatenates the text forms (§3.7); NULL makes it NULL.
- `NOT`, `AND`, `OR`: three-valued logic; a value is true when non-zero after numeric conversion.
- `x BETWEEN a AND b` is `x >= a AND x <= b` with `x` evaluated once.
- `IS NULL`, `ISNULL`, `NOTNULL`, `IS NOT NULL`, `NOT NULL`.
- `x IS [NOT] TRUE` and `x IS [NOT] FALSE` are truth tests: `2 IS TRUE` is 1 (while `2 IS 1` is 0); `NULL IS FALSE` is 0.
- `x [NOT] LIKE p [ESCAPE e]`: SQLite's built-in LIKE (`%`, `_`, ASCII letters folded); a pattern over 50000 bytes is an error; an ESCAPE of NULL gives NULL, and it must be one character. sqlio evaluates `patternCompare` without its recursion (only the latest `%` ever backtracks), so the results are SQLite's but a pattern such as `%a` repeated to the limit, which overflows a 1 MiB stack in SQLite's recursive form, does not. `GLOB`, `REGEXP`, `MATCH`: `UNSUPPORTED`.
- `CASE [x] WHEN ... THEN ... [ELSE ...] END`, evaluating only what decides the result.
- Unary `-`, `+`, `~`; `-INT64_MIN` is the REAL 9.223372036854775808e18.
- Precedence and associativity are those of `parse.y` (lang_expr "Operators"); note that `NOT` binds less tightly than the comparisons.

### 3.6 CAST ([lang_expr](https://www.sqlite.org/lang_expr.html#castexpr), `sqlite3VdbeMemCast`)

`CAST(expr AS type-name)`; the type name gives an affinity (§3.2, NUMERIC when no word matches). NULL stays NULL. Otherwise:
- **INTEGER:** TEXT by its integer prefix; REAL truncated toward zero, saturating at the 64-bit limits; BLOB as its bytes read as TEXT.
- **REAL:** the longest numeric prefix of TEXT or BLOB (exactly `inf` → Inf, as in §3.5); INTEGER converted.
- **TEXT:** numbers rendered as in §3.7; BLOB bytes taken as text.
- **BLOB:** TEXT bytes unchanged; numbers as the bytes of their text form.
- **NUMERIC** (`sqlite3VdbeMemNumerify`): a REAL stays REAL (`CAST(3.0 AS NUMERIC)` is 3.0, while NUMERIC affinity would store 3); TEXT or BLOB that starts like an integer becomes that INTEGER even with trailing characters (`'12abc'` → 12, `'abc'` → 0); other TEXT or BLOB becomes REAL, or INTEGER if it equals an integer i with -2^51 ≤ i < 2^51 (`'3.0'` → 3, `'1e3'` → 1000).

### 3.7 Numbers as text (`vdbeMemRenderNum`, `sqlite3FpDecode`, `src/printf.c`)

- An INTEGER is its decimal digits.
- A REAL is rendered with up to 17 significant digits (`%!.17g` in SQLite's printf, `db->nFpDigit` = 17): the 17-digit form is shortened only when its digits 15–16 are `99` or 14–16 are `000` and the shorter form converts back to the same double. The 17 digits come from SQLite's 18 approximate ones rounded half up, which is not always the correctly rounded form: `CAST(1.0/3 AS TEXT)` is `'0.33333333333333332'` (correctly rounded, `…331`), while `0.1` and `49.47` stay short. The shortening is coded as SQLite codes it (the `000` case also applies when the decimal point lies at or beyond the 17 extracted digits). The `%g` layout follows: exponent form when the exponent is below -4 or above 16, written with a sign and at least two digits (`1.0e+20`, `1.0e-05`), trailing zeros removed, `.0` kept on integral values. `-0.0` is rendered `0.0`. Infinities are `Inf` and `-Inf`.
- This rendering is used by CAST AS TEXT, TEXT affinity, `||`, `length()`, `LIKE` on numbers, TEXT-affinity comparisons and `column_text`.

### 3.8 TRUE and FALSE

`TRUE` and `FALSE` are names: a column, the rowid or a result alias of that name wins (§2.4); otherwise, unquoted, they are the INTEGERs 1 and 0 (a quoted `"true"` is never the boolean). Where SQLite's parse-time constant test has already met them (as in `x IN (true)`, which is `x = +true`), they are the booleans whatever names exist (`exprNodeIsConstant`). `x IS [NOT] TRUE` and `x IS [NOT] FALSE`, with the boolean (or an alias of one) on the right, under `COLLATE` if any, test x for truth (`TK_TRUTH`): `2 IS TRUE` is 1, while `2 IS 1` and `2 IS +TRUE` are 0. Comparisons and logic give 1, 0 or NULL.

### 3.9 What is evaluated (M4-7)

Function errors (such as `abs` overflow) arise where SQLite's code evaluates the function:

- In a value (a result column, a `SET`, an argument), `AND`, `OR` and `BETWEEN` evaluate all their operands. In a condition (`WHERE`, a `CASE WHEN`) they are jumps (`sqlite3ExprIfFalse`, `sqlite3ExprIfTrue`): the first operand decides alone when it can, `NOT` turns one kind of jump into the other, and NULL stays apart from false under `NOT` (`a NOT BETWEEN 1 AND 5` never matches a NULL `a`). `x IS [NOT] TRUE/FALSE` in a condition tests x by jumps too.
- `AND` and `OR` with an operand that is always true or always false (an integer literal of 32 bits, `TRUE`, `FALSE`, or an alias of one) stand for their other operand or for that constant, which is then the only one evaluated (`sqlite3ExprSimplifiedAndOr`); so `x IN ()`, which is `0 AND x`, never evaluates x.
- A COLLATE hides a function from the parser's folding as in SQLite (`sqlite3ExprAddCollateToken` does not carry `EP_HasFunc`): `(f(x) COLLATE c) IN ()` and `0 AND (f(x) COLLATE c)` become 0 before `x` is resolved, where `f(x) IN ()` keeps `x` (M4-11a).
- `CASE`, `coalesce`, `ifnull` and `IN` evaluate only what they need. An `IN` of up to two elements, or with a non-constant one, evaluates the left operand and then each element until one matches (all of them for a NULL left operand); an `IN` of more than two constants is a lookup whose values are all evaluated first. A constant with a function is evaluated once, where it is first reached.
- The `WHERE` terms (joined by `AND`) that use no column, and every bound of the rowid, are evaluated before the first row, so their errors occur also on an empty table. `LIMIT` is evaluated first; `LIMIT 0` ends the statement there, before `OFFSET` and before any row is read.
- **ORDER BY** (`wherePathSatisfiesOrderBy`, `pushOntoSorter`, `selectInnerLoop`; M4-11a).
  - *No sort* when the rowid order gives the ORDER BY order: the rows are read forwards, or backwards for DESC, and LIMIT stops the reading, so neither later rows nor the ORDER BY terms are evaluated. That is the case:
    - without FROM (one row);
    - for a read through a rowid `=` or `IS` term (SQLite's one-row loop; a range that happens to hold one rowid, such as `BETWEEN 18 AND 18`, is sorted);
    - when, after the terms a WHERE term (joined by AND) holds, the first term left names the rowid (a rowid name or the INTEGER PRIMARY KEY, also through an alias, a result number or a column `*` gave, under any COLLATE or NULLS), or none is left. A WHERE term holds a column term if it is `column = constant`, `column IS constant` (either side; a COLLATE on the column side kept; `IS TRUE`/`IS FALSE` are truth tests, not such terms) or `column IS NULL`; for `=` and `IS` the first such term of the column must compare with the ORDER BY term's collation and its constant have no affinity or the column's. SQLite also follows chains of equal columns (`WHERE a = b AND b = 1 ORDER BY a, rowid`); sqlio sorts such a statement, which can differ only in a function error of a row SQLite would not evaluate.
    - For DESC the cursor starts at the highest rowid in the range and reads in descending batches, merging snapshot versions and the transaction's own writes in the same order (M4.5-6b). WHERE is tested before OFFSET and LIMIT. The statement keeps no buffer of the whole range. Each batch covers the keys down to its last examined key, inclusive, for transaction validation (ADR-0001). Once a streaming query returns its final LIMIT row the cursor closes, even before the next step.
  - `Limits::max_result_buffer` bounds each statement buffer (default 1 GiB, never below `SQLITE_LIMIT_LENGTH`, configured in C++ through `SessionOptions`, NFR-SEC-02). A sort counts the rows it keeps. An `INSERT ... SELECT` from its own table counts the source rows it reads first. Both count each value as its bytes plus 16. An `UPDATE` or `DELETE` counts 8 bytes per collected rowid (about 134 million rows at the default). Exceeding the limit gives `LIMIT_EXCEEDED` "result buffer limit exceeded" (`SQLITE_ERROR`), and the statement changes nothing. SQLite spills sorts to temporary files.
  - *A sort* otherwise. For a SELECT with a LIMIT clause, each row's ORDER BY terms are computed first (a term naming a result column computes that column), and the sort keeps only the first LIMIT+OFFSET rows (a negative LIMIT or an overflowing sum: all), so a row whose terms do not come before the last row kept (a tie included) is passed over before its other result columns are computed (`pDeferredRowLoad`). Without a LIMIT, and for an `INSERT ... SELECT` whose columns are the table's in order (no column list, or one naming the first columns in order without a rowid name), each row's result columns are computed first, then its terms. Ties keep the order rows were read in. sqlite_schema, whose rows are not kept in rowid order, is always sorted.
- An `UPDATE` computes a row's new rowid before its other `SET` values; an `INSERT` writes each row as it is computed (an `INSERT ... SELECT` from the table it writes reads all its rows first).

SQL on a database whose text encoding is UTF-16 is `UNSUPPORTED` in M4.

## 4. Functions of M4 ([lang_corefunc](https://www.sqlite.org/lang_corefunc.html), `src/func.c`)

Each as SQLite defines it, including argument-count errors and NULL handling:

| Function | Behaviour |
|---|---|
| `abs(X)` | INTEGER stays INTEGER (`abs(INT64_MIN)` is the error "integer overflow", `SQLITE_ERROR`); every other non-NULL argument gives a REAL (`abs('-5')` is 5.0, `abs('abc')` is 0.0); NULL → NULL |
| `length(X)` | characters of TEXT up to its first NUL; bytes of a BLOB; characters of a number's text form (§3.7); NULL → NULL |
| `lower(X)`, `upper(X)` | ASCII letters only, as SQLite without ICU |
| `coalesce(X, Y, ...)` | two or more arguments; arguments after the first non-NULL are not evaluated |
| `ifnull(X, Y)` | exactly two; Y is evaluated only if X is NULL |
| `nullif(X, Y)` | NULL if X equals Y compared *without* affinity (`nullif(1, '1')` is 1) with the collation of the first argument that has one, a column reference counting as BINARY (`nullif(col, 'A' COLLATE NOCASE)` compares with BINARY, `nullif('a', 'A' COLLATE NOCASE)` with NOCASE); else X |
| `typeof(X)` | `null`, `integer`, `real`, `text` or `blob` |
| `substr(X, Y [, Z])`, `substring` | characters of TEXT, bytes of a BLOB; SQLite's rules for a start of 0, a negative start and a negative length |
| `round(X [, Y])` | a REAL; Y clamped to 0…30; a NULL X or Y gives NULL; a value whose magnitude is above 2^52 is returned unchanged; otherwise rounded half away from zero on SQLite's decimal digits of X (it formats with `%#!.*f` and reads the text back), so `round(0.25, 1)` is 0.3 |
| `quote(X)` (M6-2) | SQL text standing for X (`quoteFunc`): `NULL`; an INTEGER's digits; a REAL as `printf("%!0.17g")` gives it, so as REAL to TEXT (§3.7) except an infinity, `9.0e+999`; TEXT up to its first NUL in single quotes, each quote doubled; a BLOB as `X'…'` in upper-case hex |
| `like(Y, X [, Z])` | the `LIKE` operator called as a function: `X LIKE Y [ESCAPE Z]` is `like(Y, X [, Z])`, as in SQLite |
| `sqlite_compileoption_used(X)` (M6-2) | 0 for every name, as sqlio has none of SQLite's compile-time options; NULL for NULL (Django asks it whether SQLite has its math functions, and registers its own when not) |

**Functions the connection registers** (M6-2; `sqlio_create_function_v2`, Python's `create_function`) are looked up before these, as SQLite's `sqlite3FindFunction` searches the connection's functions first: one registered with the call's argument count, else one registered with -1 (any), else a built-in one. A function of a built-in's name and count replaces it on the connection. A removed function keeps its entry, which still wins the lookup, so its name is then refused even where a built-in has it, as in SQLite. A call of a registered name with a count nothing has is "wrong number of arguments to function" (`SQLITE_ERROR`). A registered function runs when the expression is evaluated, holding no engine lock (the rows of a scan are copied out first); one registered as deterministic counts as constant (in the parser's constant test, as SQLite's `exprNodeIsConstantFunction` looks the connection's functions up, and in the planner: a WHERE term without columns is evaluated once before the scan only when it calls no other function, as SQLite's `exprIsDeterministic`), and a deterministic or innocuous one does not stop an autocommit retry, while any other one that ran does (ADR-0008); an IN list calling a function that is not deterministic is compared element by element, each evaluated as it is reached. Statements bind again when the connection's functions changed since their last binding; replacing or removing the function a call would use now, a built-in one included, while a statement of the connection is running is `SQLITE_BUSY`, and removing a built-in hides it on the connection, as in SQLite. Aggregates can be registered, and hide a function of their name and count; they are evaluated from M6-8b ("aggregate functions are not supported" until then).

The `LIKE` operator looks up a registered `like(pattern, value)` or `like(pattern, value, escape)` before using its built-in implementation. The same lookup applies under `NOT LIKE`. A failed registration or removal leaves the previous definition in place. The application destructor runs exactly once for each supplied object, including on an allocation failure.

Both the access planner and the ordering planner treat a call without `SQLIO_DETERMINISTIC` as variable. In particular, `WHERE v = f()` cannot by itself satisfy `ORDER BY v` when the function can return a different value for every row. SQLite 3.55.0 may omit this sort for an ordinary column. For a rowid term, descending traversal can change which rows a stateful function accepts.

Any other function name is `UNSUPPORTED` (a fixed message, without the name: NFR-SEC-03). The built-in functions are deterministic, so they do not stop an autocommit retry (ADR-0008).

## 5. Rows and the rowid

- `rowid`, `oid` and `_rowid_` name the rowid, unless the table declares a column with that name, which then wins. The INTEGER PRIMARY KEY is the rowid.
- Rows are read through the transaction: each read and scan is recorded for validation (ADR-0001). A `WHERE` that compares the rowid with constants or parameters reads a point or a range; any other `WHERE` reads the whole table and records it as one scan, so a concurrent write to the table makes the statement's transaction conflict (ADR-0001; indexes in M6 narrow this).
- `changes` and `total_changes` count the rows inserted, updated or deleted by the attempt that committed (ADR-0008).

## 6. Errors

Each error carries an sqlio code and the SQLite result code an application expects (ADR-0008's table, completed by M4-1 with `SQLITE_ERROR`, `SQLITE_MISMATCH` and `SQLITE_FULL`, each a new sqlio status, and `SQLITE_CONSTRAINT_ROWID` under the existing `CONSTRAINT`). Their classes match SQLite's; the texts differ (ADR-0003):

| Case | SQLite code |
|---|---|
| Syntax error; unknown table, column or function; wrong number of arguments; an out-of-range `?NNN`, ORDER BY term or column count; expression too deep; `abs` overflow | `SQLITE_ERROR` |
| Outside this subset | `SQLITE_ERROR` (sqlio's `UNSUPPORTED`, naming the construct) |
| A write (or BEGIN IMMEDIATE/EXCLUSIVE) on a connection opened read-only, or to a file that is read-only for sqlio | `SQLITE_READONLY` |
| `datatype mismatch` | `SQLITE_MISMATCH` |
| Duplicate rowid | `SQLITE_CONSTRAINT_PRIMARYKEY` with an INTEGER PRIMARY KEY, else `SQLITE_CONSTRAINT_ROWID` |
| Statement or value too long | `SQLITE_TOOBIG` |
| No rowid left (§9) | `SQLITE_FULL` |
| A bind index out of range; a column read without a row or outside the row | `SQLITE_RANGE` |
| An I/O error, nothing committed | `SQLITE_IOERR` |
| A COMMIT whose outcome is unknown (written, not made durable) | `SQLITE_IOERR_FSYNC` (M4-10) |

The C ABI (M4-10) returns these codes, the primary code unless extended codes are on, and every row of ADR-0008's table but `NO_MEMORY` is provoked through it in `tests/unit/capi/capi_test.cpp` (`NO_MEMORY` is checked as a mapping in `result_codes_test.cpp`; an allocation failure through the ABI is caught and returned as `SQLITE_NOMEM`).

## 7. Limits ([limits](https://www.sqlite.org/limits.html), `core/limits.h`)

| Limit | Default | SQLite's default | Error |
|---|---|---|---|
| SQL text (§1) | 1,000,000,000 bytes (16 MiB until M5-5) | 1,000,000,000 bytes | `SQLITE_TOOBIG` |
| Bound parameters | 32766 | 32766 | `SQLITE_ERROR` |
| TEXT or BLOB value | 1,000,000,000 bytes (64 MiB until M5-5) | 1,000,000,000 bytes | `SQLITE_TOOBIG` |
| Expression nesting depth | 1000 | 1000 | `SQLITE_ERROR` ("Expression tree is too large") |
| Parser nesting (constructs waiting for an expression: operators, parentheses, calls, CASE, ...) | 200 levels | 2500 entries of the parser stack (`SQLITE_LIMIT_PARSER_DEPTH`) | `SQLITE_ERROR` |
| Columns per table and per result | 2000 | 2000 | `SQLITE_ERROR` ("too many columns") |

Each is set per connection within the ceilings of `core/limits.h` (the `limit` function of ADR-0008).

`SQLITE_LIMIT_COLUMN` covers the columns of a new table, result columns, ORDER BY terms, UPDATE assignments and the width of a multi-row VALUES list. A single VALUES row can still fill an existing table wider than the limit. As in SQLite 3.55.0, preparing CREATE TABLE also needs room for the five assignments to `sqlite_schema` and preparing DROP TABLE needs one for the root page. An existing table skipped by IF NOT EXISTS and a missing table skipped by IF EXISTS require no schema update.

## 8. Verification

- M4-2: every rule of §3 and §4 has rows in a table of cases run on both engines, and a fuzz target compares random expressions.
- M4-3: texts SQLite accepts are parsed or `UNSUPPORTED`; texts SQLite rejects are rejected; a fuzz target.
- M4-11: SQLite's SQL Logic Test files over this subset, with a manifest of what is skipped and why (M4-11b: `tests/conformance/slt`, `tests/conformance/manifests/slt.txt`, `sqlio_slt`; 51,569 records pass, 59,746 skipped, none fails), and a random SQL generator over this grammar comparing both engines (M4-11a: `tests/conformance/sql_generator`, through the SQL differential harness `tests/conformance/sql_differential`; `sqlio_sqldiff` runs a script or a seed's workload on both).
- M4-12: SQL histories from many connections, checked against SQLite in commit order.

## 9. Differences by design (not compared by the tests)

- **`sqlite_sequence` before its first positive row id:** SQLite writes `(table, 0)` for an AUTOINCREMENT table that has no row in `sqlite_sequence` at the end of any INSERT statement into it, even one that inserted no row or only row ids at or below 0; sqlio writes the row once an INSERT inserts a row id above 0 (then the values agree: the largest row id INSERT statements inserted).
- `SQLITE_LIMIT_LENGTH` set low (below the SQL text limit), §3.1: SQLite computes constants once before the first row (operands and arguments it factors out, `INSERT` values), so an oversized constant is TOOBIG even where no row reaches it or a branch is not taken; sqlio computes a value when it is reached. SQLite's `UPDATE` reads the unchanged columns and computes the new values interleaved by column, sqlio computes the new values first, so of two errors in one row the first reported can differ. A column used only by `typeof()`, `length()` of a blob or `IS NULL` is checked by SQLite when its value fits in its page, sqlio never checks it (§3.1). The declared types of result columns (`sqlio_column_decltype`, since M6-2b) are checked only by `tests/unit/capi/decltype_test.cpp`, not by the differential harnesses. sqlio also bounds what one statement buffers (`max_result_buffer`, §3.9), which SQLite does not.

- **New rowids.** SQLite gives a new row `max(rowid) + 1` (1 in an empty table), and random free rowids once `INT64_MAX` is used (`SQLITE_FULL` with AUTOINCREMENT). sqlio allocates from a per-table counter outside validation, so concurrent inserts do not conflict (file format spec §13; compatibility matrix): after the highest row is deleted, or after a rollback or retry, its next rowid is higher than SQLite's. Once the counter has handed out `INT64_MAX`, an insert without an explicit rowid tries up to 100 random rowids from 1 to 2^62 as SQLite does (`OP_NewRowid`, since M5-6), and fails with `SQLITE_FULL` only if all are taken; with AUTOINCREMENT it fails at once, as in SQLite. The differential tests therefore compare rows by their explicit columns and do not compare automatically allocated rowids or `last_insert_rowid`.
- **Default limits:** the SQL text and a value have SQLite's 1,000,000,000 bytes since M5-5 (owner, 2026-12-24; 16 MiB and 64 MiB before). The tests set the oracle's limits to sqlio's with `sqlite3_limit`.
- **Parser nesting** (§7): sqlio refuses a text nested more than 200 levels deep (operators waiting for an operand, parentheses, function calls, CASE, CAST, ...), where SQLite's limit is 2500 entries of its LALR parser stack, which a recursive-descent parser cannot count. Each level takes at most a few entries of SQLite's stack, so every text within sqlio's limit is within SQLite's, and every text SQLite refuses for depth sqlio refuses too; texts between the two limits (such as 300 nested parentheses) are refused only by sqlio.
- **Statement-level rollback** on `SQLITE_TOOBIG`, `SQLITE_FULL` and `SQLITE_NOMEM` (§2.6), where SQLite rolls the transaction back unless the statement uses a statement journal.
- **The snapshot of a deferred transaction** is taken at `BEGIN`, not at the first read (ADR-0008).
- **A dropped table and older snapshots:** once a commit drops a table, its pages are freed, and a transaction whose snapshot is older than that commit gets `SNAPSHOT_TOO_OLD` when it reads the table, where a SQLite reader keeps its WAL snapshot of the table until its read transaction ends (owner decision, 2026-12-21). Once a later DDL statement has let the dropped table's object go (M4-14; transactions and cursors that used the table keep it), such a transaction gets `SNAPSHOT_TOO_OLD` already when it binds a statement naming the table, also one that would read no row (`LIMIT 0`).
- **Page numbers of DDL in one transaction:** at commit the tables a transaction dropped are dropped first, then the tables it created are created in the order of its statements. A transaction that creates a table before it drops another gives the new table a page from the freelist where SQLite, dropping later, gives it a new one: the files differ in root pages, not in content.
- **A DDL commit that fails** (out of memory, I/O error, or refused) may have made readers of a table it was dropping fail with `SNAPSHOT_TOO_OLD` while it ran; the table then stays as it was.
- **DROP TABLE while a statement of the connection reads:** SQLite refuses it with `SQLITE_LOCKED` ("database table is locked", `OP_Destroy`); sqlio drops the table. While the drop is not committed, the reading statement goes on with its snapshot; once it commits (in autocommit at once), the reader fails with `SNAPSHOT_TOO_OLD` when its buffered rows run out, as any reader of a dropped table (found in M5-6; to settle in M6 with the DDL work, roadmap).
- **An interrupt that reaches a write before it has begun:** SQLite keeps the transaction (nothing was written), sqlio rolls it back as for any interrupted write (§4) (found in M5-6).
- **A SELECT still reading while its own connection writes:** SQLite leaves what it then sees undefined (it may see the new rows, as a rowid scan does); sqlio's SELECT reads its snapshot and does not see them. The differential tests read such a SELECT to its end before the connection writes (M5-6).
- **A SELECT whose transaction a failed `COMMIT` rolls back:** sqlio rolls the transaction back where SQLite's failed `COMMIT` leaves it open, and the SELECT fails with `ABORT` (`SQLITE_ABORT_ROLLBACK`) on its next step. An explicit `ROLLBACK` behaves as SQLite's since M5-6 (§4), except that SQLite's rows of a sort (or anything it has materialized) are already out of the tables, so such a SELECT reads on in SQLite even after a schema change, where sqlio's fails.
- **Constants that SQLite computes at the statement's start.** SQLite factors a constant subexpression out of its loops (`sqlite3ExprCodeRunJustOnce`): one whose top carries `EP_HasFunc` runs once where it is first reached (as sqlio evaluates it), but one without that flag that still holds a function — possible only through a COLLATE, which does not carry the flag (`sqlite3ExprAddCollateToken`) — is computed in the program's prologue, before anything else, even when no row is read: `SELECT round((abs(-9223372036854775808) COLLATE nocase), c) FROM t WHERE 0` fails in SQLite with "integer overflow" and returns no row in sqlio. Which places factor so depends on SQLite's code generator (a non-constant function's arguments and the operands it codes through `sqlite3ExprCodeTemp`, not an IN's left operand nor inside another factored constant); sqlio does not model it (found by M4-11a's generator; its COLLATE operands avoid such constants).
- **The first AUTOINCREMENT table** brings `sqlite_sequence` into its transaction (M4-11a), as SQLite does; two concurrent transactions that each create the first AUTOINCREMENT table of a database therefore conflict like two creations of one name. SQLite, with one writer, never has two.
- **Commit conflicts** of plain transactions (`SQLITE_BUSY_SNAPSHOT`), which SQLite, with one writer, does not have (ADR-0001, ADR-0008).
- **The C ABI** (M4-10, `include/sqlio/sqlio.h`):
  - Connections of one process to one file share one engine. A connection opened read-only shares an engine open for writing and stays read-only; a connection opened for writing while the file's engine is open read-only in the process fails with `SQLITE_BUSY` until the read-only connections have closed (owner decision, 2026-12-22). SQLite opens each connection on its own.
  - `:memory:`, an empty name, `SQLITE_OPEN_MEMORY` and `mode=memory` give a private in-memory database of at most 1 GiB; SQLite's empty name gives a private temporary file. With `cache=shared` in a URI, an in-memory database with a name (`file:<name>?mode=memory&cache=shared`, `file::memory:?cache=shared`) is shared by every connection of the process that opens that name, and gone with the last of them, as SQLite shares it (M6-2c; the name compared exactly after `%HH` decoding; an empty name stays a private temporary database; the last `cache` parameter counts); the connections share one engine, as connections to a file do, so their transactions run under MVCC, not SQLite's shared-cache table locks (no `SQLITE_LOCKED`, no `read_uncommitted`). `cache=shared` on a file is refused (`SQLITE_ERROR`), and so are `vfs=` and any open flag besides the access modes, `URI`, `MEMORY`, `NOMUTEX`, `PRIVATECACHE` and `EXRESCODE` (`SQLITE_MISUSE`). Other URI parameters are ignored, as SQLite leaves them to its VFS.
  - A connection read-only by its flags, or on a file that cannot be written, refuses writes, DDL and BEGIN IMMEDIATE when they run (`SQLITE_READONLY`), as SQLite does.
  - A file that cannot be opened (missing without CREATE, a directory, no access) is `SQLITE_CANTOPEN`; a read-write open of a file that may only be read fails so too, where SQLite falls back to a read-only connection.
  - The default limits are sqlio's (§7); `sqlio_limit` clamps to SQLite's hard limits. COMPOUND_SELECT, VDBE_OP, ATTACHED, LIKE_PATTERN_LENGTH, TRIGGER_DEPTH, WORKER_THREADS, PARSER_DEPTH, SCHEMA, TRIGGER_STEPS and CTES are kept and reported but bound nothing yet.
  - `txn_state` and `db_readonly` know only `main` (and NULL). Other names, `temp` included, give -1. In autocommit, `txn_state` reports READ while a SELECT with FROM is returning rows, including after a successful COMMIT or a ROLLBACK that kept the cursor open. A SELECT without FROM does not start a database read.
  - A nonpositive `busy_timeout` disables waiting, including when the setting precedes completion of a deferred open.
  - A call that enters a connection while another thread is inside a call on it returns `SQLITE_MISUSE` and changes nothing (functions that return a value give 0, NULL or -1; `errcode` and `errmsg` always answer); SQLite serializes such calls with its mutex (ADR-0010).
  - Result rows and column names stay valid until the statement's own next step, reset or finalize; a ROLLBACK by another statement leaves the row readable, and the next step reads on, or fails with `SQLITE_ABORT_ROLLBACK` if the transaction changed the schema (§4).
  - Error messages are fixed texts without names, values or paths (NFR-SEC-03). An error a registered function reports (`sqlio_result_error`) is "user-defined function raised exception", whatever its text, where SQLite gives the function's own message (CPython's `sqlite3` gives that same fixed text for a Python function's exception).
  - A statement parsed before a registered function changed keeps the parse-time constant test of the old definitions (whether `x IN (f())` is rewritten as `x = +f()`), while it binds to the new one; SQLite prepares such a statement again, parse included.
  - A registered function may not use its own connection (any C ABI call on it from inside the function is `SQLITE_MISUSE`; in Python the function fails); SQLite and CPython allow it.
  - `rowid = f()` with `f` not deterministic is a plain WHERE term, evaluated for each row; SQLite seeks with one call of `f`. A deterministic function in a term without columns is called once before the scan and again for each row (SQLite: once).
  - xDestroy of a replaced or removed function runs once no prepared statement uses its definition (at the statement's next binding or finalize); SQLite runs it at once. A removal's own pApp is destroyed at once; SQLite keeps it on the removed entry.
