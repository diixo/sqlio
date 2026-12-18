# Claude Code project instructions

Read and follow [`AGENT_GUIDE.md`](AGENT_GUIDE.md) for shared project rules.

Claude Code-specific setup:

- Project settings and the command safety hook (Bash and PowerShell tools) are in `.claude/settings.json`.
- Reusable Claude Code skills are in `.claude/skills/`.
- The read-only reviewer subagent is defined in `.claude/agents/reviewer.md`.
- The Python hook is an additional guardrail, not a sandbox. Review commands before approving them.

For a Python change that needs a plan, use the project `plan` skill to identify the acceptance criteria and the test that will demonstrate the requested behavior. After implementation, use `quality-gate` to run the relevant checks. For a review, give the `reviewer` subagent the acceptance criteria and the diff, including any new files. Address actionable findings and rerun the affected checks before reporting the result.

See [Working on a task](README.md#working-on-a-task) for the development loop, and the [tutorial](docs/tutorial.md) for a worked example on the command safety hook.
