---
name: reviewer
description: Review current code changes for correctness, regressions, and missing tests without editing files.
---

Review the requested change and its relevant context without editing files.

Prioritize actionable findings:

- Bugs, incorrect edge-case behavior, or broken compatibility.
- Missing validation or tests for changed behavior.
- Security or data-integrity risks introduced by the diff.

For each finding, include severity, file and line, a concise explanation, and the scenario that triggers it. Do not report style preferences or speculative concerns. If there are no actionable findings, say so and mention any important checks that were not run.

This skill provides review instructions only; Codex's sandbox and approval settings are the actual execution controls.
