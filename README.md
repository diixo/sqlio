# Project name

<!-- Replace this section with a description of your project. See "Adapting the template" below. -->

Describe what this project does, who it is for, and how to run it.

## About this template

This repository is a template for developing Python projects with an AI assistant, Claude Code or Codex, in a repeatable loop. You state the task and define what "done" means. The assistant makes the change, runs the tests, and prepares the result for review. You look at the code changes and the check results and decide whether the work is ready to merge.

The template provides:

- Shared rules for agents and people in [`AGENT_GUIDE.md`](AGENT_GUIDE.md)
- Planning, verification, and review skills for both assistants
- A read-only reviewer subagent for Claude Code
- A Claude Code hook that blocks known destructive Bash and PowerShell commands, with tests
- A GitHub Actions workflow that runs the tests on every push and pull request

New to this workflow? Work through the [tutorial](docs/tutorial.md) first.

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

1. Install Python 3.10+ and choose Claude Code or Codex.
2. Open this repository in VS Code or from your assistant's command line.
3. Read the instructions for your assistant above.
4. Run the tests from the repository root:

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

1. **State the task with `/plan`.** Name the files involved, the behavior you want, and how to tell it works. The assistant reads the code and tests and answers with acceptance criteria, the files to change, and the test that will demonstrate the behavior. Planning changes nothing.

   > /plan Read `<files>`. `<What should change>`. Acceptance criteria: `<input>` gives `<expected result>`; `<existing behavior>` keeps working. Write a failing test first.

2. **Implement test first.** Ask the assistant to write the test, run it, and confirm that it fails for the right reason before changing the code.
3. **Verify with `/quality-gate`.** The assistant runs the relevant tests, inspects the full diff, and reports exactly which checks ran and how they ended.
4. **Review.** Ask the assistant to give the `reviewer` subagent the acceptance criteria and the diff, including new files. Go through the findings and rerun the tests if the code changed.
5. **Open a pull request.** Ask for a short description of the behavior before and after the change, plus the test results. Check CI before merging.

In Codex, the same steps use `$plan`, `$quality-gate`, and `$reviewer`.

## Adapting the template

After creating a repository from this template:

1. **Describe your project** in the first section of this README, and remove this section once you are done.
2. **Put your code and tests in place.** Tests go in `tests/` as `test_*.py` files; the test command, [`AGENT_GUIDE.md`](AGENT_GUIDE.md), and [`ci.yml`](.github/workflows/ci.yml) all run `discover -s tests`. If you change the layout, for example to `src/` with an installable package, or switch to pytest, update the test command in all three places. A directory that `unittest` cannot import is skipped without a warning, so confirm the number of tests found in the output.
3. **Check the hook's Python command** in [`.claude/settings.json`](.claude/settings.json) for your platform, as described under [Claude Code](#claude-code).
4. **Add dependencies only when needed.** The template itself needs no virtual environment and no extra packages.
5. **Decide about the tutorial.** [`docs/tutorial.md`](docs/tutorial.md) is safe to keep or delete; nothing else depends on it.

To offer this repository as a template on GitHub, turn on **Settings → General → Template repository**.

## Safety checks

The hook is tested in `tests/test_guard_dangerous_command.py`. GitHub Actions runs the tests on every push and pull request.

The Claude hook checks commands from the Bash and PowerShell tools and blocks a limited list of known destructive commands. It is not a sandbox, and the list does not cover every dangerous command. Codex uses its own sandbox and approval rules. Neither replaces reviewing commands and changes yourself.

## Costs and secrets

Cost depends on the assistant, the model, the context size, and the tools used. If your assistant supports a spending limit, set one there. Never commit API keys, tokens, or other secrets to the repository; use the assistant's own authentication or a secrets manager.

## Credits

The idea comes from the [Claude Code Pro course by FoxmindEd](https://foxminded.ua/claude-code-pro/). This adaptation uses Python instead of JavaScript.
