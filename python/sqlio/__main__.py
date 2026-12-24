"""A simple SQL shell for sqlio: ``python -m sqlio [filename] [sql]`` (roadmap M5-9).

Written after CPython's ``python -m sqlite3`` (Lib/sqlite3/__main__.py, added
in 3.12), so it behaves as that one does: with an SQL argument it executes
it, prints the rows and exits (1 on an error); without one it starts a REPL,
a thin wrapper around ``code.InteractiveConsole``, that runs each complete
statement (``complete_statement``) with ``execute()`` on a cursor of a
connection in autocommit mode (``isolation_level=None``). The differences:
it names sqlio and its version where CPython names SQLite's, and passes
argparse's ``color=`` only from 3.14, which added it (the package supports
3.11+).
"""

import sys
from argparse import ArgumentParser
from code import InteractiveConsole
from textwrap import dedent

import sqlio

# IDLE uses CTRL-D for EOF on all platforms (gh-102628).
if sys.platform == "win32" and "idlelib.run" not in sys.modules:
    EOF_KEY = "CTRL-Z"
else:
    EOF_KEY = "CTRL-D"


def execute(c, sql, suppress_errors=True):
    """Execute sql on c (a cursor or a connection) and print the rows.

    An error is printed to stderr as "<class> (<error name>): <message>";
    unless suppress_errors (the REPL), the process then exits with 1.
    """
    try:
        for row in c.execute(sql):
            print(row)
    except sqlio.Error as e:
        tp = type(e).__name__
        try:
            print(f"{tp} ({e.sqlite_errorname}): {e}", file=sys.stderr)
        except AttributeError:
            print(f"{tp}: {e}", file=sys.stderr)
        if not suppress_errors:
            sys.exit(1)


class SqlioInteractiveConsole(InteractiveConsole):
    """A simple SQL REPL."""

    def __init__(self, connection):
        super().__init__()
        self._con = connection
        self._cur = connection.cursor()

    def runsource(self, source, filename="<input>", symbol="single"):
        """Run source if it is complete; return True if it needs more input."""
        if not source or source.isspace():
            return False
        if source[0] == ".":
            command = source[1:].strip()
            if command == "version":
                print(sqlio.sqlio_version)
            elif command == "help":
                print("Enter SQL code and press enter.")
            elif command == "quit":
                sys.exit(0)
            elif command:
                self.write(f'Error: unknown command or invalid arguments:  "{command}".\n')
        else:
            if not sqlio.complete_statement(source):
                return True
            execute(self._cur, source)
        return False


def main(*args):
    color = {"color": True} if sys.version_info >= (3, 14) else {}
    parser = ArgumentParser(description="Python sqlio CLI", prog="python -m sqlio", **color)
    parser.add_argument(
        "filename", type=str, default=":memory:", nargs="?",
        help=(
            "Database to open (defaults to ':memory:'). "
            "A new database is created if the file does not previously exist."
        ),
    )
    parser.add_argument(
        "sql", type=str, nargs="?",
        help="An SQL query to execute. Any returned rows are printed to stdout.",
    )
    parser.add_argument(
        "-v", "--version", action="version",
        version=f"sqlio version {sqlio.sqlio_version}",
        help="Print the sqlio version",
    )
    args = parser.parse_args(*args)

    if args.filename == ":memory:":
        db_name = "a transient in-memory database"
    else:
        db_name = repr(args.filename)

    banner = dedent(f"""
        sqlio shell, running on sqlio version {sqlio.sqlio_version}
        Connected to {db_name}

        Each command will be run using execute() on the cursor.
        Type ".help" for more information; type ".quit" or {EOF_KEY} to quit.
    """).strip()
    sys.ps1 = "sqlio> "
    sys.ps2 = "   ... "

    con = sqlio.connect(args.filename, isolation_level=None)
    try:
        if args.sql:
            # SQL given on the command line: execute it directly.
            execute(con, args.sql, suppress_errors=False)
        else:
            # No SQL given: start the REPL.
            console = SqlioInteractiveConsole(con)
            try:
                import readline  # noqa: F401
            except ImportError:
                pass
            console.interact(banner, exitmsg="")
    finally:
        con.close()

    sys.exit(0)


if __name__ == "__main__":
    main(sys.argv[1:])
