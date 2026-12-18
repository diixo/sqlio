# Shared agent guidelines

These rules apply whether the repository is being changed with Claude Code, Codex, or by a person.

## Before changing code

- Read the relevant implementation, tests, and documentation first.
- Confirm the requested behavior and identify observable acceptance criteria.
- For multi-file or ambiguous work, make a short plan. Ask the user when a product or safety decision cannot be inferred.
- Preserve unrelated working-tree changes.

## While working

- Prefer the smallest complete change and reuse existing project patterns.
- Do not add dependencies unless the task needs them.
- Do not expose secrets, disable checks, or run destructive commands.
- Add or update tests for behavior changes and directly related documentation.
- Keep error handling explicit; do not hide failures behind success-shaped fallbacks.

## Before handing off

- Run the narrowest relevant tests, then broader checks if needed.
- Review the diff for regressions, accidental files, and unrelated changes.
- Report what changed, which checks ran, and any remaining limitations.

## Repository checks

- Windows: `py -3 -m unittest discover -s tests -p "test_*.py" -v`
- macOS/Linux: `python3 -m unittest discover -s tests -p "test_*.py" -v`
- GitHub Actions runs the tests on pushes and pull requests.
