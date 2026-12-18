---
name: quality-gate
description: Verify a software change with focused tests, diff inspection, and a concise delivery report.
---

Run this workflow after implementation:

1. Read the changed files and inspect the complete diff.
2. Select the narrowest test or lint command covering the behavior. Run it and wait for its result.
3. If checks fail, diagnose the cause and fix only issues related to the change; rerun the checks.
4. Check for accidental files, unrelated edits, missing docs, and unsafe generated output.
5. Report the change, exact checks and outcomes, and any remaining limitations. Never claim a check passed if it was not run.
