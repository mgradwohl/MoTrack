#!/usr/bin/env python3
"""tools/ci_scope.py -- whether a pull request changes only documentation, so CI can skip its long steps.

Usage, in a checkout made with `fetch-depth: 2`:
    python -I -X utf8 tools/ci_scope.py

Writes `docs_only=true` or `docs_only=false` to $GITHUB_OUTPUT and prints the reason. Every job in
.github/workflows/ci.yml runs it, and each long step has the condition `docs_only != 'true'`, so a missing answer
runs everything. The answer is `true` only when all of these hold:
- the event is a pull request into main. Checks belong to a commit, not to a pull request: an answer for another
  target branch would still count after the pull request was changed to target main;
- the checked-out commit is GitHub's merge of that pull request: two parents, the second one its head;
- that merge changes something in main, and every change is to a file in the list below, as an ordinary file
  (no link, submodule or executable file). A rename counts as a deletion and an addition.

Exits 1 when git or the event file cannot be read. That fails the job, and with it the required check.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# Nothing that builds, tests or packages MoTrack may read these files; tests/**/*.md does not qualify, for example.
_FILES = frozenset({
    ".github/copilot-instructions.md",
    ".github/pull_request_template.md",
    "AGENTS.md",
    "CLAUDE.md",
    "CONTRIBUTING.md",
    "README.md",
})
_MARKDOWN_FOLDERS = ("docs/", ".github/ISSUE_TEMPLATE/")

_NO_FILE = "000000"
_ORDINARY_FILE = "100644"


def is_documentation(path: str) -> bool:
    """Whether a repository path is in the list of documentation files."""
    return path in _FILES or (path.startswith(_MARKDOWN_FOLDERS) and path.endswith(".md"))


def _git(root: Path, *args: str) -> bytes:
    return subprocess.run(["git", "-C", str(root), *args], check=True, stdout=subprocess.PIPE).stdout


def changes(root: Path, old: str, new: str) -> list[tuple[str, str, str]]:
    """(old mode, new mode, path) of every file that differs between two commits."""
    fields = _git(root, "diff-tree", "-r", "-z", "--raw", "--no-renames", old, new).split(b"\0")
    if fields.pop() != b"" or len(fields) % 2:
        raise ValueError("unexpected output from git diff-tree")
    result = []
    for header, path in zip(fields[::2], fields[1::2], strict=True):
        parts = header.decode("ascii").split(" ")
        if len(parts) != 5 or not parts[0].startswith(":"):
            raise ValueError(f"unexpected output from git diff-tree: {header!r}")
        result.append((parts[0][1:], parts[1], path.decode("utf-8", "surrogateescape")))
    return result


def decide(event_name: str, event: dict, root: Path) -> tuple[bool, str]:
    """Whether CI may skip its long steps, and why."""
    if event_name != "pull_request":
        return False, f"the event is {event_name!r}, not a pull request"
    # Both are read first, so an incomplete event is an error whatever is checked out.
    base, head = event["pull_request"]["base"]["ref"], event["pull_request"]["head"]["sha"]
    if base != "main":
        return False, "the pull request does not target main"
    _, *parents = _git(root, "rev-list", "--parents", "--max-count=1", "HEAD").decode("ascii").split()
    if len(parents) != 2 or parents[1] != head:
        return False, "the checked-out commit is not GitHub's merge of the pull request's head"
    changed = changes(root, parents[0], "HEAD")
    if not changed:
        return False, "the pull request changes nothing in main"
    for old_mode, new_mode, path in changed:
        if not is_documentation(path):
            return False, f"it changes {path!r}"
        if not {old_mode, new_mode} <= {_NO_FILE, _ORDINARY_FILE}:
            return False, f"{path!r} is not an ordinary file (modes {old_mode} and {new_mode})"
    return True, f"all {len(changed)} changed files are documentation"


def main() -> int:
    try:
        event = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text(encoding="utf-8"))
        docs_only, reason = decide(os.environ["GITHUB_EVENT_NAME"], event, ROOT)
        with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8", newline="\n") as output:
            output.write(f"docs_only={'true' if docs_only else 'false'}\n")
    except (OSError, KeyError, TypeError, ValueError, subprocess.CalledProcessError) as error:
        print(f"ci_scope: cannot decide what to run: {error!r}", file=sys.stderr)
        return 1
    print(f"Documentation only: {'yes' if docs_only else 'no, so every step runs'} ({reason}).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
