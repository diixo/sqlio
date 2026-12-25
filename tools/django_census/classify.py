"""Classify the captured SQL of Django's test suite by what sqlio refuses
(roadmap M6-1). Usage: classify.py CAPTURE.json REPORT.md

For every group of statements the capture recorded (capture_runner.py), its
sample is given to sqlio:

- CREATE TABLE is executed in a fresh in-memory database, as written;
- everything else is prepared, not executed, in a database holding a
  simplified copy of every table the suite created (its columns and declared
  types, the INTEGER PRIMARY KEY kept, every constraint left out, built by
  reading each CREATE TABLE back through the standard library's sqlite3), so
  that statements bind against real tables and stop at what sqlio refuses
  rather than at a missing table.

The first thing sqlio refuses in a statement is its blocker (the engine
stops there; a statement may hold more). Blockers are ranked by how many
tests ran a statement they block. The engine's messages name the construct
but not a function (NFR-SEC-03), so a refused function is named from the
statement: the called names that are not sqlio's functions.
"""

import collections
from contextlib import closing
import json
import re
import sqlite3
import sys

import sqlio

# The scalar functions of the SQL subset (sql/spec.md §4) and LIKE.
SQLIO_FUNCTIONS = {
    "abs", "coalesce", "ifnull", "length", "lower", "upper", "nullif",
    "round", "substr", "substring", "typeof", "like", "quote", "sqlite_compileoption_used",
}
SQL_WORDS = {
    "in", "values", "exists", "not", "and", "or", "as", "on", "using", "cast",
    "case", "when", "then", "else", "end", "select", "from", "where", "over",
    "filter", "references", "primary", "key", "unique", "check", "foreign",
    "table", "index", "into", "set", "default", "integer", "varchar", "real",
    "text", "blob", "decimal", "numeric", "bigint", "smallint",
    "having", "group", "by", "order", "limit", "offset", "union", "intersect",
    "except", "join", "inner", "left", "outer", "cross", "distinct", "all",
    "escape", "null", "is", "between", "collate", "asc", "desc", "nulls",
    "returning", "conflict", "do", "update", "insert", "delete", "with",
    "recursive", "partition", "rows", "range", "preceding", "following",
}
_CALL = re.compile(r"(?<![\w\"'.])([A-Za-z_][A-Za-z0-9_]*)\s*\(")
_QUOTED = re.compile(r"\"(?:[^\"]|\"\")*\"|'(?:[^']|'')*'")
_SAVEPOINT = re.compile(r'"s\d+_x\d+"')  # Django's generated savepoint names


def is_test(label):
    """A test's id, not <setup> or a class's set-up."""
    return not label.startswith("<") and not label.endswith("(setUpClass)")


def first_word(sql):
    words = sql.lstrip("( ").split(None, 2)
    head = words[0].upper() if words else ""
    if head in {"CREATE", "DROP", "ALTER"} and len(words) > 1:
        second = words[1].upper()
        if second in {"UNIQUE", "TEMP", "TEMPORARY"} and len(words) > 2:
            second = words[2].split(None, 1)[0].upper()
        return f"{head} {second}"
    return head


def quote_identifier(name):
    return '"' + name.replace('"', '""') + '"'


def simplified_tables(groups):
    """CREATE TABLE statements of columns only, from every table created."""
    tables = {}
    for group in groups.values():
        sample = group["sample"]
        if first_word(sample) != "CREATE TABLE":
            continue
        with closing(sqlite3.connect(":memory:")) as probe:
            try:
                probe.execute(sample)
            except sqlite3.Error:
                continue
            for (name,) in probe.execute("SELECT name FROM sqlite_schema WHERE type = 'table'"):
                if name in tables or name.startswith("sqlite_"):
                    continue
                cols = probe.execute("SELECT * FROM pragma_table_xinfo(?)", (name,)).fetchall()
                pks = [c for c in cols if c[5]]
                parts = []
                for _cid, cname, ctype, _notnull, _default, pk, _hidden in cols:
                    if pk and len(pks) == 1 and ctype.upper() == "INTEGER":
                        ctype = "INTEGER PRIMARY KEY"
                    parts.append(f"{quote_identifier(cname)} {ctype}".rstrip())
                tables[name] = f'CREATE TABLE {quote_identifier(name)} ({", ".join(parts)})'
    return tables


def refused_functions(sql):
    text = _QUOTED.sub("", sql)
    names = {m.group(1).lower() for m in _CALL.finditer(text)}
    return sorted(n for n in names - SQLIO_FUNCTIONS - SQL_WORDS)


def classify(con, sample):
    """None if sqlio takes the statement, else (blocker, detail)."""
    try:
        if first_word(sample) == "CREATE TABLE":
            fresh = sqlio.connect(":memory:", isolation_level=None)
            try:
                fresh.execute(sample)
            finally:
                fresh.close()
        else:
            stmt, _tail = con._engine().prepare(sample)
            if stmt is not None:
                stmt.finalize()
        return None
    except (sqlio.Error, sqlio._sqlio.Error) as e:  # the DB-API's, or the native prepare's
        message = str(e)
        if message in ("this function is not supported", "the function is not supported",
                       "no such function"):
            names = refused_functions(sample)
            return ("functions: " + ", ".join(names) if names else "a function", message)
        return (message, getattr(e, "sqlite_errorname", type(e).__name__))


def main(capture_path, report_path):
    captured = json.load(open(capture_path, encoding="utf-8"))
    groups = {}
    for key, group in captured.items():  # merge what differs only in a savepoint's name
        merged = groups.setdefault(_SAVEPOINT.sub('"s_x"', key), {"sample": group["sample"], "tests": []})
        merged["tests"] = sorted(set(merged["tests"]) | set(group["tests"]))
    con = sqlio.connect(":memory:", isolation_level=None)
    built = 0
    for ddl in simplified_tables(groups).values():
        try:
            con.execute(ddl)
            built += 1
        except sqlio.Error:
            pass

    blockers = collections.defaultdict(lambda: {"groups": 0, "tests": set(), "example": None})
    per_function = collections.defaultdict(set)
    tests_all = set()
    tests_blocked = collections.defaultdict(set)
    ok_groups = 0
    by_kind = collections.Counter()
    for key, group in groups.items():
        tests = set(group["tests"])
        tests_all |= tests
        result = classify(con, group["sample"])
        if result is None:
            ok_groups += 1
            continue
        blocker, _detail = result
        by_kind[first_word(group["sample"])] += 1
        entry = blockers[blocker]
        entry["groups"] += 1
        entry["tests"] |= tests
        if entry["example"] is None or len(key) < len(entry["example"]):
            entry["example"] = key
        if blocker.startswith("functions: "):
            for name in blocker[len("functions: "):].split(", "):
                per_function[name] |= {t for t in tests if is_test(t)}
        for t in tests:
            tests_blocked[t].add(blocker)

    real_tests = {t for t in tests_all if is_test(t)}
    class_setups = {t for t in tests_all if t.endswith("(setUpClass)")}
    unblocked = {t for t in real_tests if t not in tests_blocked}
    ranked = sorted(blockers.items(), key=lambda kv: (-len(kv[1]["tests"]), kv[0]))
    single = collections.Counter(next(iter(b)) for t, b in tests_blocked.items()
                                 if len(b) == 1 and is_test(t))

    def short(sql, n=110):
        sql = sql.replace("|", "\\|")
        return sql if len(sql) <= n else sql[: n - 1] + "…"

    lines = [
        "# Census of the SQL Django 5.2's test suite needs (M6-1)",
        "",
        "Generated by `tools/django_census/classify.py` from a capture of Django 5.2.20's",
        "test suite on the stock SQLite backend (`tools/django_census/README.md`).",
        "",
        f"- Statement groups (normalized): {len(groups)}; taken by sqlio as they are: {ok_groups}; refused: {len(groups) - ok_groups}.",
        f"- Tests that ran SQL: {len(real_tests)}; whose every statement sqlio takes: {len(unblocked)}"
        f" (plus {len(class_setups)} class set-ups, counted apart).",
        f"- Simplified tables built for binding: {built}.",
        "",
        "A statement's blocker is the first thing sqlio refuses in it; fixing it may reveal another.",
        "\"Tests\" counts the tests that ran at least one statement with that blocker (a class's",
        "set-up, `setUpClass` and `setUpTestData`, is counted apart, under \"Class set-ups\");",
        "\"only blocker\" counts the tests for which it is the one blocker found.",
        "",
        "\"Setup\" marks a blocker met while Django creates the test databases (migrations, before any test):",
        "it stops every test until fixed, unless the backend's feature flags keep Django from emitting it",
        "(RETURNING) or Django expects it to fail (its `SELECT JSON(...)` probe for JSON fields).",
        "",
        "| # | Blocker | Setup | Groups | Tests | Class set-ups | Only blocker | Example |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for i, (blocker, entry) in enumerate(ranked, 1):
        setup = "yes" if "<setup>" in entry["tests"] else ""
        n_tests = len({t for t in entry["tests"] if is_test(t)})
        n_classes = len(entry["tests"] & class_setups)
        lines.append(f"| {i} | {short(blocker, 70)} | {setup} | {entry['groups']} | {n_tests} | {n_classes} | "
                     f"{single.get(blocker, 0)} | `{short(entry['example'])}` |")
    if per_function:
        lines += ["", "## Functions refused, by tests", "", "| Function | Tests |", "|---|---|"]
        for name, tests in sorted(per_function.items(), key=lambda kv: -len(kv[1])):
            lines.append(f"| `{name}` | {len(tests)} |")
    lines += ["", "## Refused groups by statement kind", "", "| Kind | Groups |", "|---|---|"]
    for kind, n in by_kind.most_common():
        lines.append(f"| {kind or '(empty)'} | {n} |")
    with open(report_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print(f"{len(groups)} groups, {ok_groups} taken, {len(blockers)} blockers, "
          f"{len(unblocked)}/{len(real_tests)} tests unblocked; report {report_path}")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
