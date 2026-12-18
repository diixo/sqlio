---
name: quality-gate
description: Verify a software change with focused tests, diff inspection, and a concise delivery report.
---

Run this workflow after implementation:

1. Read the changed files and inspect the complete diff.
2. Build, then run the narrowest test covering the behavior, then the affected module and the full suite. Wait for each result.
3. If checks fail, diagnose the cause and fix only issues related to the change; rerun the checks.
4. Check for accidental files, unrelated edits, missing docs, and unsafe generated output. Confirm `docs/progress.md` and the compatibility matrix match what the tests show.
5. Report the change, exact commands and outcomes, and remaining limitations, including platforms, compilers and sanitizers not covered locally. Never claim a check passed if it was not run.
