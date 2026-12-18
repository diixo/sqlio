#!/usr/bin/env python3

import json
import re
import sys
from typing import Any


BLOCKED_PATTERNS = (
    re.compile(r"\bgit\s+reset\s+--hard\b", re.IGNORECASE),
    re.compile(r"\bgit\s+clean\s+-[^\n]*f", re.IGNORECASE),
    re.compile(r"\bgit\s+push\b[^\n]*--force(?:-with-lease)?\b", re.IGNORECASE),
    re.compile(r"\brm\s+-[^\n]*r[^\n]*f(?:[^\n]*)\b", re.IGNORECASE),
    re.compile(r"\brmdir\s+\/s\b", re.IGNORECASE),
    # PowerShell Remove-Item and its aliases, with -Recurse and -Force
    # written in full or as any unambiguous abbreviation (-r, -fo, ...).
    re.compile(
        r"\b(?:Remove-Item|rm|del|erase|ri|rd|rmdir)\b"
        r"(?=[^\n]*\s-(?:r|re|rec|recu|recur|recurs|recurse)\b)"
        r"(?=[^\n]*\s-(?:fo|for|forc|force)\b)",
        re.IGNORECASE,
    ),
    re.compile(r"\bformat(?:\.com)?\s+[a-z]:", re.IGNORECASE),
)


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
    command = tool_input.get("command") if isinstance(tool_input, dict) else None
    if not isinstance(command, str):
        print(
            "PreToolUse hook input did not contain tool_input.command.",
            file=sys.stderr,
        )
        deny("Hook input did not contain tool_input.command; command denied.")
        return

    if any(pattern.search(command) for pattern in BLOCKED_PATTERNS):
        deny(
            "This command matches a destructive-operation guardrail. "
            "Inspect the target and perform the operation manually if it is intentional."
        )


if __name__ == "__main__":
    main()
