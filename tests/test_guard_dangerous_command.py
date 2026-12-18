import json
import re
import subprocess
import sys
import unittest
from pathlib import Path


CLAUDE_DIR = Path(__file__).resolve().parents[1] / ".claude"
HOOK_PATH = CLAUDE_DIR / "hooks" / "guard_dangerous_command.py"
SETTINGS_PATH = CLAUDE_DIR / "settings.json"


def run_hook(
    command: str, tool_name: str = "Bash"
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(HOOK_PATH)],
        input=json.dumps({"tool_name": tool_name, "tool_input": {"command": command}}),
        capture_output=True,
        check=False,
        text=True,
    )


def guard_matchers() -> list[str]:
    settings = json.loads(SETTINGS_PATH.read_text(encoding="utf-8"))
    return [
        entry["matcher"]
        for entry in settings["hooks"]["PreToolUse"]
        if any(
            "guard_dangerous_command.py" in hook["command"]
            for hook in entry["hooks"]
        )
    ]


class HookSettingsTests(unittest.TestCase):
    def test_guard_runs_for_bash_and_powershell_tools(self) -> None:
        matchers = guard_matchers()
        self.assertTrue(matchers, "guard hook is not registered for PreToolUse")

        for tool_name in ("Bash", "PowerShell"):
            with self.subTest(tool_name=tool_name):
                self.assertTrue(
                    any(re.fullmatch(matcher, tool_name) for matcher in matchers),
                    f"no guard matcher covers the {tool_name} tool: {matchers}",
                )


class PowerShellToolTests(unittest.TestCase):
    def test_blocks_destructive_powershell_commands(self) -> None:
        commands = (
            r"Remove-Item C:\data -Recurse -Force",
            r"Remove-Item C:\data -r -force",
            r"rm C:\data -Recurse -Force",
            r"del C:\data -Recurse -Force",
            r"ri C:\data -r -fo",
            r"rmdir C:\data -fo -rec",
        )

        for command in commands:
            with self.subTest(command=command):
                result = run_hook(command, "PowerShell")
                self.assertEqual(result.returncode, 0)
                hook_output = json.loads(result.stdout)["hookSpecificOutput"]
                self.assertEqual(hook_output["permissionDecision"], "deny")

    def test_allows_ordinary_powershell_commands(self) -> None:
        commands = (
            "git status --short",
            r"Remove-Item .\temporary-file.txt",
            r"Remove-Item .\build -Recurse",
            r"Get-ChildItem C:\data -Recurse -Force",
        )

        for command in commands:
            with self.subTest(command=command):
                result = run_hook(command, "PowerShell")
                self.assertEqual(result.returncode, 0)
                self.assertEqual(result.stdout, "")


class GuardDangerousCommandTests(unittest.TestCase):
    def test_blocks_known_destructive_git_and_shell_commands(self) -> None:
        commands = (
            "git reset --hard HEAD~1",
            "git clean -fd",
            "git push origin main --force",
            "git push origin main --force-with-lease",
            "rm -rf ./data",
            r"Remove-Item C:\data -Recurse -Force",
            r"Remove-Item C:\data -Force -Recurse",
            "format C:",
        )

        for command in commands:
            with self.subTest(command=command):
                result = run_hook(command)
                self.assertEqual(result.returncode, 0)
                output = json.loads(result.stdout)
                hook_output = output["hookSpecificOutput"]
                self.assertEqual(hook_output["permissionDecision"], "deny")
                self.assertEqual(hook_output["hookEventName"], "PreToolUse")

    def test_allows_ordinary_development_commands(self) -> None:
        commands = (
            "git status --short",
            "python -m unittest discover -s tests",
            "rm ./temporary-file.txt",
            "git push origin feature-branch",
        )

        for command in commands:
            with self.subTest(command=command):
                result = run_hook(command)
                self.assertEqual(result.returncode, 0)
                self.assertEqual(result.stdout, "")

    def test_denies_malformed_hook_input(self) -> None:
        result = subprocess.run(
            [sys.executable, str(HOOK_PATH)],
            input="not-json",
            capture_output=True,
            check=False,
            text=True,
        )

        self.assertEqual(result.returncode, 0)
        self.assertIn("Unable to parse PreToolUse hook input", result.stderr)
        self.assertEqual(
            json.loads(result.stdout)["hookSpecificOutput"]["permissionDecision"],
            "deny",
        )

    def test_denies_hook_input_without_a_command(self) -> None:
        result = subprocess.run(
            [sys.executable, str(HOOK_PATH)],
            input=json.dumps({"tool_input": {}}),
            capture_output=True,
            check=False,
            text=True,
        )

        self.assertEqual(result.returncode, 0)
        self.assertIn("did not contain tool_input.command", result.stderr)
        hook_output = json.loads(result.stdout)["hookSpecificOutput"]
        self.assertEqual(
            hook_output["permissionDecision"],
            "deny",
        )
        self.assertIn("tool_input.command", hook_output["permissionDecisionReason"])


if __name__ == "__main__":
    unittest.main()
