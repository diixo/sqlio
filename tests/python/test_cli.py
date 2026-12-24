"""The shell ``python -m sqlio`` (roadmap M5-9), as CPython's ``python -m sqlite3``."""

import subprocess
import sys

import pytest

import sqlio


def run(*args, stdin=None):
    # No stdin given: an empty one, so a call that wrongly starts the REPL
    # ends at once rather than reading the terminal.
    return subprocess.run(
        [sys.executable, "-m", "sqlio", *args],
        input=stdin, stdin=None if stdin is not None else subprocess.DEVNULL,
        capture_output=True, text=True, timeout=60,
    )


def sqlite3_cli_differs(*args, stdin=None):
    """The sqlio shell's (returncode, stdout) and the sqlite3 shell's, when they differ."""
    ours = run(*args, stdin=stdin)
    theirs = subprocess.run(
        [sys.executable, "-m", "sqlite3", *args],
        input=stdin, stdin=None if stdin is not None else subprocess.DEVNULL,
        capture_output=True, text=True, timeout=60,
    )
    def without_prompts(out, prompts):  # each shell has its own
        for prompt in prompts:
            out = out.replace(prompt, "")
        return out
    a = (ours.returncode, without_prompts(ours.stdout, ("sqlio> ", "   ... ")))
    b = (theirs.returncode, without_prompts(theirs.stdout, ("sqlite> ", "    ... ")))
    return None if a == b else (a, b)


needs_sqlite3_cli = pytest.mark.skipif(sys.version_info < (3, 12), reason="python -m sqlite3 is 3.12+")


# Non-interactive: the SQL argument.

def test_an_sql_argument_prints_the_rows_and_exits_with_0():
    r = run(":memory:", "SELECT 1, 'a', NULL, 2.5, x'ff', x''")
    assert (r.returncode, r.stdout, r.stderr) == (0, "(1, 'a', None, 2.5, b'\\xff', b'')\n", "")


def test_a_statement_without_rows_prints_nothing():
    r = run(":memory:", "CREATE TABLE t(a)")
    assert (r.returncode, r.stdout, r.stderr) == (0, "", "")


def test_each_call_commits_to_the_file(tmp_path):
    db = str(tmp_path / "cli.db")
    assert run(db, "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)").returncode == 0
    assert run(db, "INSERT INTO t(b) VALUES ('x'), ('y')").returncode == 0
    r = run(db, "SELECT a, b FROM t ORDER BY a")
    assert (r.returncode, r.stdout) == (0, "(1, 'x')\n(2, 'y')\n")
    con = sqlio.connect(db)  # the file holds them: autocommit
    try:
        assert con.execute("SELECT b FROM t ORDER BY a").fetchall() == [("x",), ("y",)]
    finally:
        con.close()


def test_an_error_is_printed_with_its_name_and_exits_with_1():
    r = run(":memory:", "SELECT * FROM missing")
    assert (r.returncode, r.stdout) == (1, "")
    # The engine's fixed message, without the name (spec §9, NFR-SEC-03).
    assert r.stderr == "OperationalError (SQLITE_ERROR): no such table\n"


def test_two_statements_in_the_argument_are_an_error():
    # execute() takes one statement, as sqlite3's shell does.
    r = run(":memory:", "SELECT 1; SELECT 2")
    assert (r.returncode, r.stdout) == (1, "")
    assert r.stderr == "ProgrammingError: You can only execute one statement at a time.\n"


def test_the_version_and_the_help():
    r = run("-v")
    assert (r.returncode, r.stdout) == (0, f"sqlio version {sqlio.sqlio_version}\n")
    r = run("-h")
    assert r.returncode == 0
    assert r.stdout.startswith("usage: python -m sqlio [-h] [-v] [filename] [sql]")


@needs_sqlite3_cli
@pytest.mark.parametrize("sql", [
    "SELECT 1, 'a', NULL, 2.5, x'00ff', -0.0, 9223372036854775807",
    "SELECT * FROM missing",
    "SELECT 1; SELECT 2",
    "CREATE TABLE t(a)",
    "SELEC 1",
])
def test_the_same_output_and_status_as_the_sqlite3_shell(sql):
    assert sqlite3_cli_differs(":memory:", sql) is None


@needs_sqlite3_cli
@pytest.mark.parametrize("sql", ["SELECT * FROM missing", "SELECT 1; SELECT 2", "SELEC 1"])
def test_the_same_error_line_as_the_sqlite3_shell_but_the_message(sql):
    # "<class> (<error name>): " the same; the message is the engine's own,
    # a fixed text without names (spec §9, NFR-SEC-03).
    ours, theirs = run(":memory:", sql), subprocess.run(
        [sys.executable, "-m", "sqlite3", ":memory:", sql],
        stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=60)
    assert ours.stderr.partition(": ")[0] == theirs.stderr.partition(": ")[0]
    assert ours.stderr.count("\n") == theirs.stderr.count("\n") == 1


# Interactive: the REPL, its input from stdin.

def test_the_repl_runs_complete_statements_and_dot_commands():
    r = run(stdin=(
        "CREATE TABLE t(a);\n"
        "INSERT INTO t VALUES (1), (2);\n"
        "SELECT a\n"           # incomplete: more input
        "  FROM t\n"
        "  ORDER BY a;\n"
        ".version\n"
        ".help\n"
        "\n"
        ".\n"
        ".quit\n"
        "SELECT 'not reached';\n"
    ))
    assert r.returncode == 0
    lines = r.stdout.replace("sqlio> ", "").replace("   ... ", "").splitlines()
    assert lines == ["(1,)", "(2,)", sqlio.sqlio_version, "Enter SQL code and press enter."]
    assert "not reached" not in r.stdout
    assert "sqlio shell, running on sqlio version " + sqlio.sqlio_version in r.stderr
    assert "Connected to a transient in-memory database" in r.stderr
    assert "Each command will be run using execute() on the cursor." in r.stderr
    eof = "CTRL-Z" if sys.platform == "win32" else "CTRL-D"
    assert f'Type ".help" for more information; type ".quit" or {eof} to quit.' in r.stderr


def test_the_repl_reports_an_error_and_goes_on():
    r = run(stdin="SELECT * FROM missing;\n.nope\nSELECT 3;\n")
    assert r.returncode == 0
    assert "(3,)" in r.stdout
    assert "OperationalError (SQLITE_ERROR): no such table\n" in r.stderr
    assert 'Error: unknown command or invalid arguments:  "nope".' in r.stderr


def test_the_repl_ends_at_end_of_input_and_drops_an_incomplete_statement(tmp_path):
    db = str(tmp_path / "repl.db")
    r = run(db, stdin="CREATE TABLE t(a);\nINSERT INTO t VALUES (7)")  # no ';'
    assert r.returncode == 0
    assert f"Connected to {db!r}" in r.stderr
    r = run(db, "SELECT a FROM t")
    assert (r.returncode, r.stdout) == (0, "")  # the table, without the row


@needs_sqlite3_cli
def test_the_repl_prints_what_the_sqlite3_shell_prints():
    script = "CREATE TABLE t(a, b);\nINSERT INTO t VALUES (1, 'x'), (NULL, x'01');\nSELECT * FROM t\n;\nSELECT a FROM t WHERE a IS NULL;\n"
    assert sqlite3_cli_differs(stdin=script) is None


# In process, as CPython's tests call main().

def test_main_in_process(capsys):
    from sqlio.__main__ import main
    with pytest.raises(SystemExit) as exit:
        main([":memory:", "SELECT 40 + 2"])
    assert exit.value.code == 0
    assert capsys.readouterr().out == "(42,)\n"
    with pytest.raises(SystemExit) as exit:
        main([":memory:", "SELECT x"])
    assert exit.value.code == 1
    assert capsys.readouterr().err == "OperationalError (SQLITE_ERROR): no such column\n"
