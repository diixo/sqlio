# SQL: the subset of M4

**Status:** Proposed (M4-1), for the owner's approval before any SQL code. **Requirements:** FR-SQL-01, FR-SQL-02, FR-SQL-04, FR-SQL-05, FR-TX-09. **Decisions:** [ADR-0001](../adr/0001-concurrency-control.md) (transactions, DDL), [ADR-0003](../adr/0003-sql-front-end-and-execution.md) (own parser, iterator executor), [ADR-0008](../adr/0008-sqlite-api-equivalents-and-exclusive-transactions.md) (API equivalents, exclusive transactions), [ADR-0010](../adr/0010-c-abi-form.md) (the C ABI).

The authority for every behaviour below is SQLite 3.55.0, the version pinned for the tests. sqlite.org's documents are cited by page: [lang](https://www.sqlite.org/lang.html), [lang_expr](https://www.sqlite.org/lang_expr.html), [datatype3](https://www.sqlite.org/datatype3.html), [lang_corefunc](https://www.sqlite.org/lang_corefunc.html), [limits](https://www.sqlite.org/limits.html). Where a page and the pinned source disagree, the source wins and the difference is noted here. Every rule is checked by differential tests (M4-2, M4-11): the same statement on both engines must give the same values, the same types, the same order where ORDER BY fixes it, and an error of the same class.

Anything outside this subset fails with `UNSUPPORTED` and a message naming the construct (FR-SQL-04). Nothing is approximated: a statement either runs as SQLite runs it or is refused.

## 1. Text and tokens ([lang_keywords](https://www.sqlite.org/lang_keywords.html), tokenizer of the source)

- SQL text is UTF-8. A statement longer than `Limits::max_sql_length` (default 16 MiB) is `LIMIT_EXCEEDED`.
- Keywords are case-insensitive. A keyword is an identifier where SQLite allows it as one (its fallback rules); words SQLite always reserves are refused as names.
- Identifiers: plain (letters, digits, `_`, `$` not first, and bytes ≥ 0x80), or quoted with `"..."`, `[...]` or `` `...` ``, with the quote doubled inside. Names compare case-insensitively for ASCII letters only, as in SQLite.
- Double-quoted strings are identifiers only (SQLite built with `SQLITE_DQS=0`, as the test oracle is): `"abc"` that names no column is an error, not the string `'abc'`.
- String literals: `'...'` with `''` for a quote. BLOB literals: `X'...'` with an even number of hex digits.
- Numbers: decimal integers, which become REAL when they do not fit 64 bits (as SQLite); reals with a point and/or exponent; hexadecimal `0x...` up to 64 bits, read as a two's-complement integer.
- Comments: `-- ...` to the end of the line, and `/* ... */` (an unterminated one ends at the end of the text).
- Parameters: `?` (the next number) and `?NNN` (1 to `Limits::max_bind_parameters`). Named parameters (`:name`, `@name`, `$name`) are `UNSUPPORTED` until M5.
- A text holds one or more statements separated by `;`. Preparing returns the first one and the rest of the text (the prepare tail, ADR-0008); empty statements are skipped.

## 2. Statements

### 2.1 CREATE TABLE ([lang_createtable](https://www.sqlite.org/lang_createtable.html))

`CREATE TABLE [IF NOT EXISTS] name ( column-def [, column-def]* [, table-constraint]* )`

- `column-def`: `name [type-name] [column-constraint]*`. The type name is kept as written (its words and an optional `(n)` or `(n, m)`) and gives the column's affinity (§3.2).
- In M4 the only constraint is **PRIMARY KEY** that makes the column the rowid: a column of type `INTEGER` (exactly that word, any case) with `PRIMARY KEY [ASC]` as a column constraint, or `PRIMARY KEY (column)` as the table constraint naming such a column; `AUTOINCREMENT` after it. Any other PRIMARY KEY needs an index on the table, written in transactions only from M6: `UNSUPPORTED`. `PRIMARY KEY DESC` on an INTEGER column, which SQLite does not make the rowid, is `UNSUPPORTED` too.
- `UNIQUE`, `NOT NULL`, `CHECK`, `DEFAULT`, `COLLATE`, `REFERENCES`, `GENERATED`, `CONSTRAINT name` and conflict clauses: `UNSUPPORTED` until M6 (FR-SQL-03).
- `TEMP`/`TEMPORARY`, a schema name (`main.t`), `AS SELECT`, `WITHOUT ROWID`, `STRICT`: `UNSUPPORTED`.
- The SQL text stored in `sqlite_schema` is the statement as SQLite would store it: `CREATE TABLE` followed by the rest of the text exactly as written, `IF NOT EXISTS` removed (as SQLite does).
- A name starting with `sqlite_` is refused, as SQLite refuses it. A table that exists already is an error unless `IF NOT EXISTS`.
- At most 2000 columns per table (SQLite's default `SQLITE_MAX_COLUMN`); a name used twice is an error.

### 2.2 DROP TABLE ([lang_droptable](https://www.sqlite.org/lang_droptable.html))

`DROP TABLE [IF EXISTS] name`. Its rows and pages are freed at commit. `sqlite_schema`, `sqlite_sequence` and other `sqlite_` tables cannot be dropped. A table with indexes, triggers or views that use it is `UNSUPPORTED` until M6.

### 2.3 INSERT ([lang_insert](https://www.sqlite.org/lang_insert.html))

`INSERT INTO name [( column [, column]* )] { VALUES ( expr [, expr]* ) [, ( ... )]* | select-stmt | DEFAULT VALUES }`

- Columns left out get NULL (there are no DEFAULT clauses in M4); the rowid is chosen as in [the M3 rules](../file_format/spec.md) (a per-table counter; an explicit rowid moves it on). Each value is converted by the column's affinity (§3.3).
- A value for the INTEGER PRIMARY KEY must be an integer after the INTEGER affinity, or NULL (a new rowid); anything else is `datatype mismatch`, an error of class `MISMATCH` (SQLite's `SQLITE_MISMATCH`).
- An existing rowid is `CONSTRAINT` (`SQLITE_CONSTRAINT_PRIMARYKEY`).
- `OR REPLACE` / `OR IGNORE` / other conflict clauses, `REPLACE INTO`, upsert (`ON CONFLICT`), `RETURNING`, a schema name, `WITH`: `UNSUPPORTED`.

### 2.4 SELECT ([lang_select](https://www.sqlite.org/lang_select.html))

`SELECT [ALL] result-column [, result-column]* [FROM name [[AS] alias]] [WHERE expr] [ORDER BY ordering-term [, ordering-term]*] [LIMIT expr [{OFFSET | ,} expr]]`

- `result-column`: `*`, `name.*` or `expr [[AS] alias]`. `*` lists the columns in declared order; the rowid is not included unless named (`rowid`, `oid`, `_rowid_`, or the INTEGER PRIMARY KEY).
- Without FROM, the expressions are evaluated once (`SELECT 1 + 1`).
- One table only in M4. Joins, subqueries, compound selects (`UNION`, ...), `DISTINCT`, `GROUP BY`, `HAVING`, aggregate functions, window functions, `WITH`, `VALUES` as a select, `INDEXED BY` and table-valued functions: `UNSUPPORTED` until M6 or later.
- `ordering-term`: `expr [COLLATE name] [ASC | DESC] [NULLS {FIRST | LAST}]`. An integer constant `k` means the k-th result column; a bare name matching a result alias means that column. Without ORDER BY the order of rows is undefined, and differential tests compare such results as multisets.
- `LIMIT n OFFSET m` and `LIMIT m, n` as in SQLite: the expressions must be integers after the NUMERIC affinity; a negative limit means none; a negative offset counts as 0.
- Column names of the result follow `sqlite3_column_name`: the alias if there is one; for a column reference, the column's name as declared; for other expressions, the text of the expression as written.

### 2.5 UPDATE and DELETE ([lang_update](https://www.sqlite.org/lang_update.html), [lang_delete](https://www.sqlite.org/lang_delete.html))

`UPDATE name SET column = expr [, column = expr]* [WHERE expr]` and `DELETE FROM name [WHERE expr]`.

- Every `SET` expression sees the row as it was before the update. Assigning the INTEGER PRIMARY KEY moves the row to that rowid: `CONSTRAINT` if another row has it.
- `UPDATE ... FROM`, `ORDER BY`/`LIMIT` on UPDATE and DELETE, `OR` conflict clauses, `RETURNING`, a column list `(a, b) = (...)`: `UNSUPPORTED`.

### 2.6 Transactions ([lang_transaction](https://www.sqlite.org/lang_transaction.html))

`BEGIN [DEFERRED | IMMEDIATE | EXCLUSIVE] [TRANSACTION]`, `COMMIT` / `END [TRANSACTION]`, `ROLLBACK [TRANSACTION]`.

- `BEGIN` and `BEGIN DEFERRED` start a transaction whose snapshot is taken at `BEGIN` (ADR-0001; `txn_state` is READ from then, a documented difference). Its commit may get `CONFLICT`, reported as `SQLITE_BUSY_SNAPSHOT` (ADR-0008).
- `BEGIN IMMEDIATE` and `BEGIN EXCLUSIVE` start an exclusive transaction (ADR-0008, M4-9): it never conflicts; other writers' commits wait while it runs; readers are not blocked.
- Outside `BEGIN`, each statement is its own transaction (autocommit), retried after a conflict as ADR-0001 allows.
- `SAVEPOINT`, `RELEASE`, `ROLLBACK TO`: `UNSUPPORTED` until M6.
- DDL inside a transaction is transactional (ADR-0001, D22): `CREATE TABLE` and `DROP TABLE` take effect at commit; a transaction that used a table conflicts with a concurrent commit that changed or dropped it.

### 2.7 Not in M4

`CREATE`/`DROP` `INDEX`, `VIEW`, `TRIGGER`; `ALTER TABLE`; `PRAGMA`; `ATTACH`/`DETACH`; `VACUUM`; `ANALYZE`; `REINDEX`; `EXPLAIN`: `UNSUPPORTED` (the roadmap gives their milestones).

## 3. Values ([datatype3](https://www.sqlite.org/datatype3.html))

### 3.1 Storage classes

NULL, INTEGER (signed 64-bit), REAL (IEEE 754 double), TEXT (UTF-8; files in UTF-16 are read-only and their text is read as UTF-8, file format spec §8), BLOB. A TEXT or BLOB longer than `Limits::max_value_size` is `LIMIT_EXCEEDED` (`SQLITE_TOOBIG`). A REAL NaN becomes NULL, as in SQLite.

### 3.2 Column affinity

From the declared type name, by SQLite's rules in this order: contains `INT` → INTEGER; else contains `CHAR`, `CLOB` or `TEXT` → TEXT; else contains `BLOB` or no type → BLOB; else contains `REAL`, `FLOA` or `DOUB` → REAL; else NUMERIC. (These are the ones sqlite-mt's file reader already applies.)

### 3.3 Conversion on store

- TEXT affinity: INTEGER and REAL become TEXT (SQLite's rendering of the number, §3.6); NULL and BLOB stay.
- NUMERIC affinity: a TEXT that is a well-formed number (leading and trailing spaces allowed) becomes INTEGER if it is an integer that fits, or if it is a real with no fractional part that fits ("1.0" → 1, as SQLite stores it); otherwise REAL; other TEXT, BLOB and NULL stay. A REAL with no fractional part that fits an INTEGER is stored as INTEGER only for INTEGER and NUMERIC affinity, as SQLite does.
- INTEGER affinity: as NUMERIC.
- REAL affinity: as NUMERIC, then an INTEGER is stored as INTEGER on disk but reads back as REAL (SQLite's storage of reals with integer values in REAL columns).
- BLOB affinity: nothing changes.

### 3.4 Comparison

- Before `=`, `<`, `IN` and the others: if one operand is a column with INTEGER, REAL or NUMERIC affinity and the other is TEXT or has TEXT, BLOB or no affinity, NUMERIC affinity is applied to the other; if one operand has TEXT affinity and the other none, TEXT affinity is applied to the other (datatype3 §4.2). Expressions other than column references and `CAST` have no affinity.
- Order across classes: NULL < INTEGER and REAL (compared by value, exactly also when one is an integer beyond 2^53) < TEXT < BLOB. BLOBs compare with `memcmp`.
- TEXT compares with a collation: BINARY (bytes), NOCASE (ASCII letters folded) or RTRIM (trailing spaces ignored). The collation comes from an explicit `COLLATE` (the left operand's first) or else BINARY (columns have no COLLATE clause in M4). The comparator is the one sqlite-mt's index writer already uses (M3-8b), checked against SQLite.
- `=`, `==`, `<>`, `!=`, `<`, `<=`, `>`, `>=` give NULL if either operand is NULL; `IS` and `IS NOT` treat two NULLs as equal and give 0 or 1.

### 3.5 Arithmetic and other operators (source: `OP_Add` ... `OP_Remainder`)

- Operands of `+ - * / %` are converted to numbers as SQLite does for arithmetic: TEXT and BLOB by their longest numeric prefix (`'12abc'` is 12, `'abc'` is 0). NULL makes the result NULL.
- Two INTEGERs give an INTEGER; an overflow of `+`, `-` or `*` gives the REAL result instead. `/` truncates toward zero; division or remainder by zero gives NULL; `INT64_MIN / -1` gives the REAL result; `x % -1` is `x % 1`.
- With a REAL operand: `+ - * /` in double precision; `%` takes both operands as integers and gives the REAL of their remainder. A NaN result is NULL.
- `||` concatenates the operands as TEXT; NULL makes it NULL.
- `& | << >> ~` work on 64-bit integers after converting the operands to integers; shifts by more than 63 give 0 (or -1 for a negative value shifted right), negative shift counts shift the other way, as in SQLite.
- `NOT`, `AND`, `OR`: three-valued logic; values are true when non-zero after numeric conversion.
- `x BETWEEN a AND b` is `x >= a AND x <= b` with `x` evaluated once; `x IN (list)` compares with `=` and the affinity rules (NULL if no match and a NULL is in the list); `IS NULL`, `ISNULL`, `NOTNULL`, `IS NOT NULL`, `NOT NULL`.
- `x LIKE p [ESCAPE e]` and `NOT LIKE`: SQLite's built-in LIKE (`%`, `_`, case folding for ASCII letters only). `GLOB`, `REGEXP`, `MATCH`: `UNSUPPORTED` until needed.
- `CASE [x] WHEN ... THEN ... [ELSE ...] END`.
- Unary `-`, `+`, `~`, `NOT`; `-INT64_MIN` is the REAL 9.223372036854775808e18.
- Operator precedence and associativity are SQLite's (lang_expr "Operators").

### 3.6 CAST ([lang_expr, CAST expressions](https://www.sqlite.org/lang_expr.html#castexpr))

`CAST(expr AS type-name)` applies the affinity of the type name (§3.2), with SQLite's CAST rules: to INTEGER takes the longest integer prefix of TEXT (and truncates a REAL toward zero, saturating at the 64-bit limits); to REAL takes the longest numeric prefix; to TEXT renders numbers as SQLite does (`printf("%!.15g")` for REAL, with `.0` added to integral values); to BLOB reinterprets TEXT bytes; to NUMERIC as SQLite's NUMERIC cast. NULL stays NULL.

### 3.7 Booleans and results

Comparisons and logic give the INTEGERs 1 and 0 (or NULL). `TRUE` and `FALSE` are the integers 1 and 0.

## 4. Functions of M4 ([lang_corefunc](https://www.sqlite.org/lang_corefunc.html))

Each as SQLite defines it, including its argument count errors and NULL handling:

| Function | Notes |
|---|---|
| `abs(X)` | INTEGER stays INTEGER; `abs(INT64_MIN)` is an integer overflow error; TEXT and BLOB converted to a number first; NULL → NULL |
| `length(X)` | characters for TEXT, bytes for BLOB, the length of the text form for numbers; NULL → NULL |
| `lower(X)`, `upper(X)` | ASCII letters only, as SQLite without ICU |
| `coalesce(X, Y, ...)` | two or more arguments |
| `ifnull(X, Y)` | exactly two |
| `nullif(X, Y)` | X, or NULL if X = Y (with the BINARY collation) |
| `typeof(X)` | `null`, `integer`, `real`, `text` or `blob` |
| `substr(X, Y [, Z])` and `substring` | characters of TEXT, bytes of BLOB; SQLite's rules for 0, negative start and negative length |
| `round(X [, Y])` | REAL result; SQLite's rounding |

Any other function name is `UNSUPPORTED` (named in the message). Functions are deterministic, so they do not stop an autocommit retry (ADR-0008).

## 5. Rows, rowids and results

- Rows of a table are read through the transaction: each read and scan is recorded for validation (ADR-0001). A `WHERE` on the rowid (`rowid`, `oid`, `_rowid_` or the INTEGER PRIMARY KEY) compared with constants or parameters reads a point or a range; any other `WHERE` reads the whole table and records it as one scan, so a concurrent write to the table makes the statement's transaction conflict (ADR-0001 explains why; indexes in M6 narrow this).
- `last_insert_rowid` and `changes` are those of the attempt that committed (ADR-0008).
- The rowid of a new row is allocated as M3 allocates it (outside validation); gaps after rollbacks and retries are allowed.

## 6. Errors

Errors carry an sqlite-mt code and the SQLite result code an application expects (ADR-0008's table, ADR-0010). Their classes match SQLite where the Python driver or Django depend on them; the texts differ (ADR-0003). In particular: a syntax error and an unknown table or column are `SQLITE_ERROR`; `datatype mismatch` is `SQLITE_MISMATCH`; a duplicate rowid is `SQLITE_CONSTRAINT_PRIMARYKEY`; anything outside this subset is `UNSUPPORTED` (`SQLITE_ERROR`, message naming the construct).

## 7. Limits ([limits](https://www.sqlite.org/limits.html), `core/limits.h`)

| Limit | Default | SQLite's default |
|---|---|---|
| SQL text per statement | 16 MiB | 1,000,000,000 bytes |
| Bound parameters | 32766 | 32766 |
| TEXT or BLOB value | 64 MiB | 1,000,000,000 bytes |
| Expression nesting depth | 1000 | 1000 |
| Columns per table | 2000 | 2000 |

Each is set per connection within the ceilings of `core/limits.h` (the `limit` function of ADR-0008).

## 8. Verification

- M4-2: every rule of §3 and §4 has rows in a table of cases run on both engines, and a fuzz target compares random expressions.
- M4-3: texts SQLite accepts are parsed or `UNSUPPORTED`; texts SQLite rejects are rejected; a fuzz target.
- M4-11: SQLite's SQL Logic Test files over this subset, with a manifest of what is skipped and why, and a random SQL generator over this grammar comparing both engines.
- M4-12: SQL histories from many connections, checked against SQLite in commit order.
