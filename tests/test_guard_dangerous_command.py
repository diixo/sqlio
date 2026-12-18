import json
import re
import subprocess
import sys
import time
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


class GitBypassTests(unittest.TestCase):
    """Destructive git commands written in forms the first rules missed:
    global options before the subcommand, short or refspec force pushes,
    and options before --hard."""

    def assert_denied(self, command: str) -> None:
        result = run_hook(command)
        self.assertEqual(result.returncode, 0)
        self.assertNotEqual(result.stdout, "", f"not blocked: {command}")
        hook_output = json.loads(result.stdout)["hookSpecificOutput"]
        self.assertEqual(hook_output["permissionDecision"], "deny")

    def assert_allowed(self, command: str) -> None:
        result = run_hook(command)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "", f"wrongly blocked: {command}")

    def test_blocks_global_options_before_subcommand(self) -> None:
        for command in (
            "git -C C:/git/repo push --force-with-lease=main:25bfd31 origin main",
            'git -C "C:/my repo" push --force origin main',
            "git -C 'C:/my repo' reset --hard HEAD~1",
            "git -c core.editor=vim push --force",
            "git --git-dir=.git --work-tree=. push --force",
            "git --git-dir .git push --force",
            "git --no-pager reset --hard HEAD",
            "git -C repo clean -fd",
            "git.exe push --force origin main",
        ):
            with self.subTest(command=command):
                self.assert_denied(command)

    def test_blocks_short_and_refspec_force_push(self) -> None:
        for command in (
            "git push -f origin main",
            "git push -uf origin main",
            "git push origin +main",
            "git push origin +HEAD:main",
            "git -C repo push origin +refs/heads/main:refs/heads/main",
        ):
            with self.subTest(command=command):
                self.assert_denied(command)

    def test_blocks_options_before_hard_reset(self) -> None:
        for command in ("git reset -q --hard", "git reset --quiet --hard origin/main"):
            with self.subTest(command=command):
                self.assert_denied(command)

    def test_allows_ordinary_commands_with_global_options(self) -> None:
        for command in (
            "git -C C:/git/repo push origin feature",
            "git -C repo status --short",
            "git push --follow-tags origin main",
            "git push origin main:refs/heads/main",
            "git push origin feature+fix",
            "git log --format=+%h",
            "git clean -n foo",
            "git clean -nd",
            "git reset --soft HEAD~1",
            "git push origin main && ls -f",
            "git reset --soft HEAD; echo --hard",
        ):
            with self.subTest(command=command):
                self.assert_allowed(command)

    def test_blocks_continued_lines_quoted_paths_and_escaped_spaces(self) -> None:
        for command in (
            "git push origin main \\\n  --force",
            "git push origin main `\n  --force",
            "git reset \\\r\n  --hard",
            '& "C:\\Program Files\\Git\\cmd\\git.exe" push --force origin main',
            "/usr/bin/git push -f origin main",
            'git push origin "+main"',
            "git push origin '+HEAD:main'",
            "git -C my\\ repo push --force",
            "git -C C:\\my` repo push --force",
            'bash -c "git push --force origin main"',
            "powershell -Command 'git reset --hard'",
        ):
            with self.subTest(command=command):
                self.assert_denied(command)

    def test_blocks_substitutions_subshells_and_script_blocks(self) -> None:
        for command in (
            "echo $(rm -rf ./data)",
            "echo `rm -rf ./data`",
            "(rm -rf ./data)",
            "x=$(git push --force origin main)",
            "ForEach-Object {Remove-Item $_ -Recurse -Force}",
            "$null = (Remove-Item C:\\data -Recurse -Force)",
            "Invoke-Command { Remove-Item C:\\data -Recurse -Force}",
        ):
            with self.subTest(command=command):
                self.assert_denied(command)

    def test_blocks_when_an_argument_looks_like_a_command_name(self) -> None:
        for command in (
            "git -C rm push --force origin main",
            "git push origin rd --force",
            "git push origin git --force",
            "rm -r rd -f",
            "Remove-Item -Recurse rm -Force",
        ):
            with self.subTest(command=command):
                self.assert_denied(command)

    def test_blocks_redirections_in_the_middle(self) -> None:
        for command in (
            "git push origin main 2>&1 --force",
            "rm -r 2>&1 -f ./data",
            "Remove-Item C:\\data 2>&1 -Recurse -Force",
            "git push origin main &> log.txt --force",
        ):
            with self.subTest(command=command):
                self.assert_denied(command)

    def test_blocks_prefixes_spellings_and_here_documents(self) -> None:
        for command in (
            "sudo rm -rf /",
            "cd x && rm -rf y",
            "find . -name '*.tmp' | xargs rm -rf",
            "find . -exec rm -rf {} +",
            "time git push -f",
            "rm -r -f ./data",
            "rm --recursive --force ./data",
            "rm -Rf ./data",
            "Remove-Item C:\\data -Recurse:$true -Force",
            "cat <<'EOF' > run.sh\nrm -rf ./data\nEOF",
        ):
            with self.subTest(command=command):
                self.assert_denied(command)

    def test_allows_lookalikes(self) -> None:
        for command in (
            "rm -f $(ls -r)",
            "git push origin HEAD@{u}",
            "grep -rf patterns.txt src",
            "git log --format='%h %s'",
            "git push origin main 2>&1",
        ):
            with self.subTest(command=command):
                self.assert_allowed(command)

    def test_denies_commands_too_long_to_check(self) -> None:
        result = run_hook("echo " + "a" * 200_001)
        hook_output = json.loads(result.stdout)["hookSpecificOutput"]
        self.assertEqual(hook_output["permissionDecision"], "deny")
        self.assertIn("too long", hook_output["permissionDecisionReason"])

    def test_long_commands_are_checked_quickly(self) -> None:
        # The hook has a 5-second timeout, and a timed-out hook does not block
        # the command, so checking must stay fast on any input. These inputs
        # made the earlier regular expressions backtrack for seconds or more.
        allowed = (
            "git " + "-x " * 20000 + "status",
            "git " + "-C a " * 20000 + "status",
            "git push " + "origin " * 20000,
            "git " + "--git-dir=x " * 40 + "status",
            "git " + "-C " * 60 + "status",
            "git push " * 20000,
            "rm -" + "r" * 50000,
            "rd " * 20000,
            '"' * 50000,
            # Close to the length limit: many tokens, many quoted tokens.
            '"" ' * 66_000,
            "a " * 99_000,
        )
        for command in allowed:
            with self.subTest(length=len(command), start=command[:20]):
                started = time.monotonic()
                self.assert_allowed(command)
                self.assertLess(time.monotonic() - started, 2.0)

        # A slow rule must not shield a destructive command later in the line.
        started = time.monotonic()
        self.assert_denied("git " + "--git-dir=x " * 40 + "status; rm -rf ./data")
        self.assertLess(time.monotonic() - started, 2.0)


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
