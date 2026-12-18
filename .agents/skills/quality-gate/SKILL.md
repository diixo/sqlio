---
name: quality-gate
description: Verify a software change with focused tests, diff inspection, and a concise delivery report.
---

Run this workflow after implementation:

1. Read the changed files and inspect the complete diff.
2. Build, then run the narrowest test covering the behavior, then the affected module and the full suite. Wait for each result. Check how many tests ran (`ctest` presets fail when none are found).
3. Mutation check for behavior changes: temporarily break the code the new test protects (invert a condition, drop a step, weaken a bound), confirm the mutant was really applied (the diff shows it; a text replacement can silently miss, for example on CRLF line endings) and that the build with it succeeded (otherwise the tests run the old binary; warnings as errors can reject a mutant such as `false && ...`), confirm the test fails for that reason within its time limit, restore the code in a `finally`-style step, and confirm the diff no longer contains the break.
4. If checks fail, diagnose the cause and fix only issues related to the change; rerun the checks.
5. Check for accidental files, unrelated edits, missing docs, and unsafe generated output. Confirm `docs/progress.md` and the compatibility matrix match what the tests show.
6. Report the change, exact commands and outcomes (including mutation checks), and remaining limitations, including platforms, compilers and sanitizers not covered locally. Never claim a check passed if it was not run.
