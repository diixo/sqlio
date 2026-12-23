
<p align="center">
  <img src="docs/assets/sqlite-mt-logo.svg" alt="sqlite-mt logo" width="480">
</p>

# sqlite-mt

An embedded relational database engine in strict C++17, inspired by SQLite, whose defining goal is **concurrent write transactions** on the same database while committed transactions stay serializable and durable. Python (DB-API) and Django integration are planned. The name stands for SQLite-like, multithreaded ("mt").

Databases are stored in SQLite format 3 and SQLite's WAL format: files created by SQLite 3 open and can be written, and sqlite-mt's files open in SQLite ([ADR-0007](docs/adr/0007-sqlite-format-3-compatibility.md)); content outside the supported subset opens read-only.

sqlite-mt is an independent project. It is not affiliated with, sponsored by or endorsed by the SQLite project or its authors, and it does not contain or run SQLite code.

**Status: milestones M0–M4.5 are done (Gate M4, SQL MVP, and Gate M4.5, C++ performance, passed on 2026-12-23); the current milestone is M5, the Python driver.** A single-table SQL subset (CREATE/DROP TABLE, INSERT, SELECT, UPDATE, DELETE, transactions) runs through a C ABI (`sqlite_mt_*`) and a C++ façade, with concurrent writers, checked by differential tests against the pinned SQLite; see the [compatibility matrix](docs/compatibility/matrix.md) and the [SQL subset](docs/sql/spec.md). There is no Python driver yet (M5). Do not use this for data you cannot lose.

## Performance

Gate M4.5 (2026-12-23): sqlite-mt against SQLite 3.55.0 on 100,000 rows, every commit durable, Release builds without test points on one development machine, against the M4.5 baseline taken before the optimisations ([method, full results, profile and per-task gains](docs/benchmarks/README.md)). WSL Ubuntu 22.04 with Clang:

![sqlite-mt against SQLite, the baseline and now, WSL](docs/benchmarks/gate-linux-clang-compare.svg)

![Concurrent writers against SQLite, WSL](docs/benchmarks/gate-linux-clang-writers.svg)

Concurrent writers on disjoint rows scale where SQLite's single writer does not: 2.07x SQLite with 4 threads and 4.56x with 8 in WSL, 1.90x and 2.32x on Windows; four readers beside a writer read 1.78x SQLite's rate on Windows (0.43x in WSL). Point reads, UPDATE and DELETE are at 0.4x to 1.0x SQLite (from 0.04x to 0.25x at the baseline). Behind SQLite still: the batched INSERT (0.10x), range reads (about 0.2x) and the sort (about 0.12x), costs per row in the scan and the expression evaluation that M6 rewrites and M10 takes up.

## Documents

| Document | Contents |
|---|---|
| [Specification](docs/SQLITE_CPP17_SDLC.md) | Original product and SDLC brief |
| [Requirements](docs/requirements.md) | Requirement IDs, ambiguities and proposed resolutions |
| [Architecture](docs/architecture.md) | Modules, transaction lifecycle, invariants |
| [ADRs](docs/adr/) | Concurrency control, storage, SQL front end, Python bindings, toolchain and CI, packaging, SQLite format 3, SQLite API equivalents and exclusive transactions, the conformance toolset, the C ABI |
| [SQL subset](docs/sql/spec.md) | The M4 SQL subset, value semantics and the differences from SQLite |
| [Compatibility matrix](docs/compatibility/matrix.md) | What is implemented, partial, unsupported or planned |
| [Testing strategy](docs/testing/strategy.md) | Test families and rules |
| [Roadmap](docs/roadmap.md) | Milestones, backlog with acceptance criteria, risks, traceability |
| [Progress](docs/progress.md) | Actual status, owner decisions, waivers |
| [Benchmarks](docs/benchmarks/README.md) | sqlite-mt against SQLite: method, results, profile |
| [Threat model](docs/threat-model.md) | Untrusted inputs, threats and mitigations |
| [M0 review](docs/m0-review.md) | Owner decisions taken at the end of M0 |

## Development process

Work is done with an AI assistant (Claude Code or Codex) in a repeatable loop: plan → failing test → implementation → verification → review → pull request. You state the task and what "done" means; the assistant makes the change, runs the build and tests, and prepares the result for review; you decide whether it is ready to merge. Shared rules are in [`AGENT_GUIDE.md`](AGENT_GUIDE.md).

## Choose an assistant

### Claude Code

Claude Code reads [`CLAUDE.md`](CLAUDE.md) and the project settings in `.claude/`.

- Rules: [`CLAUDE.md`](CLAUDE.md) and [`AGENT_GUIDE.md`](AGENT_GUIDE.md)
- Skills: [planning](.claude/skills/plan/SKILL.md) and [change verification](.claude/skills/quality-gate/SKILL.md)
- Reviewer: `.claude/agents/reviewer.md`
- Command safety hook (Bash and PowerShell): `.claude/settings.json` runs `.claude/hooks/guard_dangerous_command.py`

Open Claude Code from the repository root. The [hook settings](.claude/settings.json) run the script with `py -3`. If Python 3.10+ is available as `python` or `python3` in your environment, use that name instead of `py -3` in the hook command. On Linux, for example, the command is `python3 .claude/hooks/guard_dangerous_command.py`.

### Codex

Codex reads [`AGENTS.md`](AGENTS.md) and the project settings in `.codex/`.

- Rules: [`AGENTS.md`](AGENTS.md) and [`AGENT_GUIDE.md`](AGENT_GUIDE.md)
- Project settings: `.codex/config.toml` uses on-request approvals and a sandbox that can write only to the workspace
- Skills: `.agents/skills/`; invoke them with `$plan`, `$quality-gate`, or `$reviewer`
- Codex does not run the Claude Code hook. It has its own sandbox and approval prompts.

Codex loads project settings only for a trusted repository. Before trusting it, read the settings and review the trust prompt carefully.

## Getting started

1. Install CMake 3.20+, Ninja and a C++17 compiler (Visual Studio 2022 or its Build Tools with the C++ workload on Windows; GCC or Clang on Linux; Xcode command-line tools on macOS), Python 3.10+ for the agent tooling, and choose Claude Code or Codex.
2. Open this repository in VS Code or from your assistant's command line.
3. Read the instructions for your assistant above.
4. Build the engine and run its tests from the repository root. The first configure downloads the pinned GoogleTest.

   **Windows (MSVC)** — `tools\msvc.cmd` runs a command inside the 64-bit MSVC environment:

   ```powershell
   tools\msvc.cmd cmake --preset msvc-debug
   tools\msvc.cmd cmake --build --preset msvc-debug
   tools\msvc.cmd ctest --preset msvc-debug
   ```

   **Linux/macOS** — use the preset `linux-gcc`, `linux-clang` or `macos-clang`:

   ```sh
   cmake --preset linux-gcc && cmake --build --preset linux-gcc && ctest --preset linux-gcc
   ```

   Then run the agent tooling tests:

   **Windows**

   ```powershell
   py -3 -m unittest discover -s tests -p "test_*.py" -v
   ```

   If `py -3` does not find your Python installation, check the version with `python --version`. With Python 3.10+, you can run the same test command as `python -m unittest ...`.

   **macOS/Linux**

   ```sh
   python3 -m unittest discover -s tests -p "test_*.py" -v
   ```

5. To get oriented, ask the assistant: "Read the project instructions and explain how the project is organized. Don't change anything."

## Working on a task

Each change goes through the same loop. In Claude Code:

1. **State the task with `/plan`.** Name the backlog task from the [roadmap](docs/roadmap.md). The assistant reads the code, tests and ADRs and answers with acceptance criteria, requirement IDs, the files to change, and the test that will demonstrate the behavior. Planning changes nothing.

   > /plan Task M1-4 from docs/roadmap.md. Acceptance criteria as listed there; also `<extra criteria>`. Write a failing test first.

2. **Implement test first.** Ask the assistant to write the test, run it, and confirm that it fails for the right reason before changing the code.
3. **Verify with `/quality-gate`.** The assistant runs the relevant tests, inspects the full diff, and reports exactly which checks ran and how they ended.
4. **Review.** Ask the assistant to give the `reviewer` subagent the acceptance criteria and the diff, including new files. Go through the findings and rerun the tests if the code changed.
5. **Open a pull request** using the [PR template](.github/pull_request_template.md): task and requirement IDs, behavior before and after, exact checks, reviewer findings. Update [`docs/progress.md`](docs/progress.md). Check CI on every platform before merging.

In Codex, the same steps use `$plan`, `$quality-gate`, and `$reviewer`.

## Safety checks

The hook is tested in `tests/test_guard_dangerous_command.py`. GitHub Actions runs the tests on every push and pull request.

The Claude hook checks commands from the Bash and PowerShell tools and blocks a limited list of known destructive commands. It splits the command into simple commands and arguments (including subshells, command substitutions, script blocks and quoted commands such as `bash -c "..."`), and denies commands longer than 200,000 characters instead of checking them, so it always answers within its timeout. It is not a sandbox, and the list does not cover every dangerous command. Codex uses its own sandbox and approval rules. Neither replaces reviewing commands and changes yourself.

## Costs and secrets

Cost depends on the assistant, the model, the context size, and the tools used. If your assistant supports a spending limit, set one there. Never commit API keys, tokens, or other secrets to the repository; use the assistant's own authentication or a secrets manager.

## License

Licensed under the [Apache License, Version 2.0](LICENSE). Third-party components and their licenses are listed in [`docs/dependencies.md`](docs/dependencies.md).

## Credits

The development process comes from the [sdlc template](https://github.com/diixo/sdlc).
