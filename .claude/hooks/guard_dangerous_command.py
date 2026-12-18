#!/usr/bin/env python3
"""PreToolUse guard for the Bash and PowerShell tools.

Denies a limited list of known destructive commands. It is a guardrail, not a
sandbox: review commands before approving them.

The command text is split into simple commands and tokens in linear time and
the rules inspect tokens. Regular expressions over the raw text could be
written into catastrophic backtracking, and a hook that exceeds its timeout
does not block the command, so every step here must stay linear.
"""

import json
import re
import sys
from typing import Any, Dict, Iterator, List, Optional


# Longer commands are denied instead of checked, so checking always finishes
# well inside the hook timeout.
MAX_COMMAND_LENGTH = 200_000

# Backslash (POSIX shells) or backtick (PowerShell) at the end of a line
# continues the command on the next line.
_CONTINUATION = re.compile(r"(?:\\|`)\r?\n")
# Redirections such as 2>&1, >&2 and &> may appear anywhere in a command;
# they are removed so that their "&" does not end the command.
_REDIRECTION = re.compile(r"\d*>&\d*|&>>?")
# Characters that end a simple command: ; & | newlines, the brackets of
# subshells, $(...) and script blocks, and a backtick that does not escape a
# space (command substitution in POSIX shells).
_SEPARATOR = re.compile(r"[;&|\n(){}]|`(?! )")
# One argument: quoted parts, escaped spaces and other non-space characters.
# The alternatives start with different characters, so matching is linear.
_TOKEN = re.compile(r"""(?:"[^"]*"|'[^']*'|\\ |` |[^\s"'])+""")
# Quoted text is also checked as a command (bash -c "...", pwsh -Command '...').
# Unquoting removes every quote, so in practice one extra level is checked.
_MAX_NESTING = 1

_GIT_OPTIONS_WITH_VALUE = {
    "-c", "-C", "--git-dir", "--work-tree", "--namespace", "--super-prefix",
    "--config-env",
}
_POWERSHELL_REMOVE = {"remove-item", "rm", "del", "erase", "ri", "rd", "rmdir"}
_POWERSHELL_RECURSE = {"-r", "-re", "-rec", "-recu", "-recur", "-recurs", "-recurse"}
_POWERSHELL_FORCE = {"-fo", "-for", "-forc", "-force"}
_SHORT_OPTIONS_WITH_F = re.compile(r"-[A-Za-z]*f[A-Za-z]*")

# Simple patterns without nested repetition (linear).
_RAW_PATTERNS = (
    re.compile(r"\brmdir\s+/s\b", re.IGNORECASE),
    re.compile(r"\bformat(?:\.com)?\s+[a-z]:", re.IGNORECASE),
)


def _unquote(token: str) -> str:
    return token.replace('"', "").replace("'", "").replace("\\ ", " ").replace("` ", " ")


def _command_name(token: str) -> str:
    name = re.split(r"[\\/]", _unquote(token))[-1].lower()
    return name[:-4] if name.endswith(".exe") else name


def _flag_kinds(word: str) -> List[str]:
    """The kinds of destructive flag a single argument stands for."""
    kinds = []
    short = word.startswith("-") and not word.startswith("--")
    if word == "--force" or word.startswith("--force-with-lease"):
        kinds.append("push_force")
    if word == "--force" or _SHORT_OPTIONS_WITH_F.fullmatch(word):
        kinds += ["push_force", "clean_force"]
    if word.startswith("+") and len(word) > 1:  # git push origin +main
        kinds.append("push_force")
    if word == "--hard":
        kinds.append("reset_hard")
    if word == "--recursive" or (short and ("r" in word or "R" in word)):
        kinds.append("rm_recursive")
    if word == "--force" or (short and "f" in word):
        kinds.append("rm_force")
    name = word.split(":", 1)[0].lower()  # -Recurse:$true
    if name in _POWERSHELL_RECURSE:
        kinds.append("ps_recurse")
    if name in _POWERSHELL_FORCE:
        kinds.append("ps_force")
    return kinds


_WATCHED_COMMANDS = {"git"} | _POWERSHELL_REMOVE


def _simple_command_is_destructive(tokens: List[str]) -> bool:
    """Every step is one pass over the tokens, so the check is linear."""
    words = [_unquote(t) for t in tokens]
    names = [_command_name(t) for t in tokens]
    count = len(words)

    # Last position of each flag kind: "a flag follows position i" is then a
    # constant-time comparison, whatever words lie in between.
    last: Dict[str, int] = {}
    for index, word in enumerate(words):
        for kind in _flag_kinds(word):
            last[kind] = index

    def follows(kind: str, position: int) -> bool:
        return last.get(kind, -1) > position

    # For git: position of the subcommand when skipping global options that
    # start at i (-C <path>, --no-pager, ...), computed backwards in one pass.
    subcommand_at = [count] * (count + 2)
    for index in range(count - 1, -1, -1):
        word = words[index]
        if not word.startswith("-"):
            subcommand_at[index] = index
        elif word in _GIT_OPTIONS_WITH_VALUE:
            subcommand_at[index] = subcommand_at[index + 2]
        else:
            subcommand_at[index] = subcommand_at[index + 1]

    for index, name in enumerate(names):
        if name not in _WATCHED_COMMANDS:
            continue
        if name == "git":
            sub = subcommand_at[index + 1]
            subcommand = words[sub].lower() if sub < count else ""
            if subcommand == "push" and follows("push_force", sub):
                return True
            if subcommand == "reset" and follows("reset_hard", sub):
                return True
            if subcommand == "clean" and follows("clean_force", sub):
                return True
        if name == "rm" and follows("rm_recursive", index) and follows("rm_force", index):
            return True
        if (
            name in _POWERSHELL_REMOVE
            and follows("ps_recurse", index)
            and follows("ps_force", index)
        ):
            return True
    return False


def _simple_commands(text: str) -> Iterator[str]:
    text = _REDIRECTION.sub(" ", _CONTINUATION.sub(" ", text))
    yield from _SEPARATOR.split(text)


def is_destructive(text: str, depth: int = 0) -> bool:
    if any(pattern.search(text) for pattern in _RAW_PATTERNS):
        return True
    for simple in _simple_commands(text):
        tokens = _TOKEN.findall(simple)
        if _simple_command_is_destructive(tokens):
            return True
        if depth < _MAX_NESTING:
            for token in tokens:
                if ('"' in token or "'" in token) and is_destructive(
                    _unquote(token), depth + 1
                ):
                    return True
    return False


def deny(reason: str) -> None:
    print(
        json.dumps(
            {
                "hookSpecificOutput": {
                    "hookEventName": "PreToolUse",
                    "permissionDecision": "deny",
                    "permissionDecisionReason": reason,
                }
            }
        )
    )


def main() -> None:
    try:
        payload: Any = json.load(sys.stdin)
    except (json.JSONDecodeError, UnicodeDecodeError) as error:
        print(f"Unable to parse PreToolUse hook input: {error}", file=sys.stderr)
        deny("Hook could not parse its input; command denied.")
        return

    tool_input = payload.get("tool_input") if isinstance(payload, dict) else None
    command: Optional[Any] = tool_input.get("command") if isinstance(tool_input, dict) else None
    if not isinstance(command, str):
        print(
            "PreToolUse hook input did not contain tool_input.command.",
            file=sys.stderr,
        )
        deny("Hook input did not contain tool_input.command; command denied.")
        return

    if len(command) > MAX_COMMAND_LENGTH:
        deny(
            f"Command is too long to check ({len(command)} characters; the limit "
            f"is {MAX_COMMAND_LENGTH}); split it into smaller commands."
        )
        return

    if is_destructive(command):
        deny(
            "This command matches a destructive-operation guardrail. "
            "Inspect the target and perform the operation manually if it is intentional."
        )


if __name__ == "__main__":
    main()
