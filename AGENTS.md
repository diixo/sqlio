# Codex project instructions

Read and follow [`AGENT_GUIDE.md`](AGENT_GUIDE.md) for shared project rules.

Codex-specific setup:

- Project-scoped approval and workspace sandbox defaults are in `.codex/config.toml`.
- Reusable Codex skills are in `.agents/skills/`.
- Use the `reviewer` skill for a read-only review of changes. Review results yourself; a skill is guidance, not a permission boundary.
- The Claude Code hook under `.claude/` is not used by Codex. Codex uses its own approval and sandbox settings.
