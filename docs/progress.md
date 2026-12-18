# Progress

Actual status, evidence and known limitations. Update at the end of every task. A gate is "passed" only with a CI run link or an owner-approved waiver.

## Current milestone: M0 — Discovery

| Task | Status | Evidence |
|---|---|---|
| M0-1 Requirements | Draft ready for review | [`requirements.md`](requirements.md) |
| M0-2 Architecture | Draft ready for review | [`architecture.md`](architecture.md) |
| M0-3 ADRs 0001–0005 | Proposed | [`adr/`](adr/) |
| M0-4 Testing strategy, compatibility baseline, threat model | Draft ready for review | [`testing/strategy.md`](testing/strategy.md), [`compatibility/matrix.md`](compatibility/matrix.md), [`threat-model.md`](threat-model.md) |
| M0-5 SDLC adapted to C++ | Draft ready for review | `AGENT_GUIDE.md`, `.claude/agents/reviewer.md`, `.github/pull_request_template.md` |
| M0-6 Owner decisions | Waiting for owner | [`m0-review.md`](m0-review.md) |

**Gate M0:** not passed.

## Owner decisions

None recorded yet.

## Waivers

None.

## Known limitations

- No engine code exists. Nothing in the compatibility matrix is implemented.
- The local environment has MSVC only; GCC, Clang, TSan and `gh` are not installed. The local Python is 3.10, which is end of life.

## Reviews

- M0 design review, round 1 (`reviewer` subagent): 22 findings, including a critical one (scan validation by key set alone let write skew through). All addressed. External version facts (Django 5.2.8 adds Python 3.14; Python 3.10 end of life) confirmed against djangoproject.com and python.org.
- Round 2 (re-review of the fixes): F1–F10 confirmed fixed or partly fixed; 15 further findings (6 medium, 9 low), e.g. `LIMIT` scans self-conflicting, `get_or_create` inside an outer `atomic()`, cursors losing own writes after commit, long-reader limit not freeing memory. All addressed.
- These are reviews of documents only. The design is verified for real only by the M2 interleaving tests and history checker.
