---
name: plan
description: Turn a non-trivial software request into a small, verifiable implementation plan before editing.
---

Use this workflow for multi-file, ambiguous, or behavior-changing tasks.

1. Restate the requested outcome and observable acceptance criteria. Name the backlog task (e.g. M1-4) and the requirement IDs it serves; flag work outside the current milestone.
2. Inspect relevant implementation, tests, project instructions and ADRs before proposing changes. If the plan contradicts an ADR, propose a new ADR instead of deviating silently.
3. Identify the smallest set of files and checks needed.
4. Note assumptions, compatibility concerns, and any user decision that blocks implementation.
5. Present a short ordered plan. Ask for clarification when a meaningful product or safety decision cannot be inferred.

Do not edit files as part of this planning workflow. For a clear, narrowly scoped task, skip the plan and work directly.
