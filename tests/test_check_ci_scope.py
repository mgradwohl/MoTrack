#!/usr/bin/env python3
"""Tests for tools/ci_scope.py and for how .github/workflows/ci.yml uses it. They need git and no network."""

import contextlib
import importlib.util
import io
import json
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "tools" / "ci_scope.py"
WORKFLOW = REPO / ".github" / "workflows" / "ci.yml"
spec = importlib.util.spec_from_file_location("ci_scope", SCRIPT)
scope = importlib.util.module_from_spec(spec)
spec.loader.exec_module(scope)

FILE, EXECUTABLE, LINK, SUBMODULE = "100644", "100755", "120000", "160000"
BASE = {"README.md": (FILE, "Read me"), "docs/plan.md": (FILE, "Plan"), "src/main.cpp": (FILE, "int main() {}")}


class Repository:
    """A git repository whose commits are written directly, so that links and modes are the same on every platform."""

    def __init__(self, root: Path):
        self.root = root
        self.blobs: dict[str, str] = {}
        self.git("init", "--quiet")

    def git(self, *args: str, data: bytes | None = None) -> str:
        # Only these settings: not the user's, and none from the environment of a hook that runs the tests.
        env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
        env |= {"GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_NOSYSTEM": "1"}
        for role in ("AUTHOR", "COMMITTER"):
            env |= {f"GIT_{role}_NAME": "Test", f"GIT_{role}_EMAIL": "test@example.invalid"}
        result = subprocess.run(["git", "-C", str(self.root), *args], check=True, input=data, stdout=subprocess.PIPE, env=env)
        return result.stdout.decode("utf-8").strip()

    def commit(self, files: dict[str, tuple[str, str]], *parents: str) -> str:
        """A commit of exactly `files`: path to (mode, content)."""
        entries = ""
        for path, (mode, content) in files.items():
            if mode != SUBMODULE and content not in self.blobs:
                self.blobs[content] = self.git("hash-object", "-w", "--stdin", data=content.encode("utf-8"))
            entries += f"{mode} {'1' * 40 if mode == SUBMODULE else self.blobs[content]}\t{path}\0"
        self.git("read-tree", "--empty")
        self.git("update-index", "-z", "--index-info", data=entries.encode("utf-8"))
        arguments = [argument for parent in parents for argument in ("-p", parent)]
        return self.git("commit-tree", self.git("write-tree"), *arguments, "-m", "Test")

    def check_out(self, commit: str) -> None:
        self.git("update-ref", "--no-deref", "HEAD", commit)


def event(head: str, base: str = "main") -> dict:
    return {"pull_request": {"base": {"ref": base}, "head": {"sha": head}}}


class DocumentationFileTest(unittest.TestCase):
    def test_lists_only_documentation_that_nothing_else_reads(self):
        for path in ("README.md", "CONTRIBUTING.md", "AGENTS.md", "CLAUDE.md", "docs/plan.md", "docs/more/plan.md",
                     ".github/copilot-instructions.md", ".github/pull_request_template.md",
                     ".github/ISSUE_TEMPLATE/bug_report.md"):
            self.assertTrue(scope.is_documentation(path), path)
        for path in ("LICENSE", "docs/plan.txt", "docs/figure.png", "docs.md", "xdocs/plan.md", "docs/plan.md/code.cpp",
                     "Docs/plan.md", "src/README.md", "tests/corpus/README.md", "tests/fixtures/README.md",
                     "tests/fixtures/media/README.md", "tests/fixtures/docs/plan.md", "tools/toolchain.env",
                     "CMakeLists.txt", ".github/workflows/ci.yml", ".github/ISSUE_TEMPLATE/config.yml", ""):
            self.assertFalse(scope.is_documentation(path), path)

    def test_the_listed_files_exist(self):
        for path in scope._FILES:
            self.assertTrue((REPO / path).is_file(), path)
        for folder in scope._MARKDOWN_FOLDERS:
            self.assertTrue(any((REPO / folder).glob("*.md")), folder)


class DecideTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.repository = Repository(Path(folder.name))
        self.base = self.repository.commit(BASE)

    def decide(self, changed: dict, removed: tuple = (), main: dict | None = None) -> tuple[bool, str]:
        """The answer for a pull request from BASE. `main` is what main's newest commit changed since BASE."""
        main_files = BASE | (main or {})
        head_files = {path: entry for path, entry in (BASE | changed).items() if path not in removed}
        merged = {path: entry for path, entry in (main_files | changed).items() if path not in removed}
        head = self.repository.commit(head_files, self.base)
        tip = self.repository.commit(main_files, self.base) if main else self.base
        self.repository.check_out(self.repository.commit(merged, tip, head))
        return scope.decide("pull_request", event(head), self.repository.root)

    def test_documentation_only(self):
        for changed, removed in (({"docs/plan.md": (FILE, "New plan")}, ()),
                                 ({"docs/new.md": (FILE, "New"), "README.md": (FILE, "New")}, ()),
                                 ({}, ("docs/plan.md",)),
                                 ({"docs/café 日.md": (FILE, "New")}, ("docs/plan.md",))):
            with self.subTest(changed=changed, removed=removed):
                answer, reason = self.decide(changed, removed)
                self.assertTrue(answer, reason)

    def test_anything_else_runs_everything(self):
        for changed, removed in (({"src/main.cpp": (FILE, "int main() { return 1; }")}, ()),
                                 ({"docs/plan.md": (FILE, "New"), "src/main.cpp": (FILE, "New")}, ()),
                                 ({"docs/plan.md": (FILE, "New"), "tests/fixtures/README.md": (FILE, "New")}, ()),
                                 ({"docs/plan.md": (FILE, "New"), "zzz": (FILE, "New")}, ()),
                                 ({}, ("src/main.cpp",))):
            with self.subTest(changed=changed, removed=removed):
                self.assertFalse(self.decide(changed, removed)[0])

    def test_a_rename_is_a_deletion_and_an_addition(self):
        # Moving a file that is built into docs/ deletes it.
        self.assertFalse(self.decide({"docs/main.md": BASE["src/main.cpp"]}, ("src/main.cpp",))[0])
        self.assertFalse(self.decide({"src/plan.cpp": BASE["docs/plan.md"]}, ("docs/plan.md",))[0])
        self.assertTrue(self.decide({"docs/moved.md": BASE["docs/plan.md"]}, ("docs/plan.md",))[0])

    def test_only_ordinary_files(self):
        for mode in (EXECUTABLE, LINK, SUBMODULE):
            with self.subTest(mode=mode):
                answer, reason = self.decide({"docs/plan.md": (mode, "../src/main.cpp")})
                self.assertFalse(answer)
                self.assertIn(mode, reason)

    def test_a_change_from_another_mode(self):
        self.base = self.repository.commit(BASE | {"docs/plan.md": (LINK, "../README.md")})
        head = self.repository.commit(BASE, self.base)
        self.repository.check_out(self.repository.commit(BASE, self.base, head))
        self.assertFalse(scope.decide("pull_request", event(head), self.repository.root)[0])

    def test_what_main_changed_does_not_count(self):
        # Main changed a source file after the pull request started. The merge has that change already.
        answer, reason = self.decide({"docs/plan.md": (FILE, "New")}, main={"src/main.cpp": (FILE, "Changed in main")})
        self.assertTrue(answer, reason)
        self.assertFalse(self.decide({"src/main.cpp": (FILE, "New")}, main={"docs/plan.md": (FILE, "Changed in main")})[0])

    def test_a_merge_that_changes_nothing_runs_everything(self):
        self.assertFalse(self.decide({})[0])

    def test_only_a_pull_request_into_main(self):
        head = self.repository.commit(BASE | {"docs/plan.md": (FILE, "New")}, self.base)
        self.repository.check_out(self.repository.commit(BASE | {"docs/plan.md": (FILE, "New")}, self.base, head))
        root = self.repository.root
        self.assertTrue(scope.decide("pull_request", event(head), root)[0])
        self.assertFalse(scope.decide("pull_request", event(head, "some-feature"), root)[0])
        self.assertFalse(scope.decide("push", {}, root)[0])
        self.assertFalse(scope.decide("workflow_dispatch", event(head), root)[0])

    def test_only_the_merge_of_the_pull_requests_head(self):
        documentation = BASE | {"docs/plan.md": (FILE, "New")}
        head = self.repository.commit(documentation, self.base)
        # Git ignores a parent that is listed twice, so the other parents have to be other commits.
        other = self.repository.commit(BASE | {"docs/other.md": (FILE, "Other")}, self.base)
        root = self.repository.root
        for label, commit in (("not a merge", head),
                              ("no parents", self.repository.commit(documentation)),
                              ("another head", self.repository.commit(documentation, self.base, other)),
                              ("parents the other way round", self.repository.commit(documentation, head, self.base)),
                              ("three parents", self.repository.commit(documentation, self.base, head, other))):
            with self.subTest(label):
                parents = self.repository.git("rev-list", "--parents", "--max-count=1", commit).split()[1:]
                self.assertEqual(len(parents), {"not a merge": 1, "no parents": 0, "three parents": 3}.get(label, 2))
                self.repository.check_out(commit)
                answer, reason = scope.decide("pull_request", event(head), root)
                self.assertFalse(answer)
                self.assertIn("not GitHub's merge", reason)

    def test_the_checkout_must_have_the_parents(self):
        documentation = BASE | {"docs/plan.md": (FILE, "New")}
        head = self.repository.commit(documentation, self.base)
        merge = self.repository.commit(documentation, self.base, head)
        self.repository.check_out(merge)
        self.repository.git("update-ref", "refs/heads/merge", merge)
        # With a depth of 1, git says that the merge has no parents, so everything runs.
        for depth, expected in (("2", True), ("1", False)):
            with self.subTest(depth=depth), tempfile.TemporaryDirectory() as folder:
                clone = Path(folder) / "clone"
                self.repository.git("clone", "--quiet", "--bare", f"--depth={depth}", "--branch=merge",
                                    self.repository.root.as_uri(), str(clone))
                self.assertEqual(scope.decide("pull_request", event(head), clone)[0], expected)


class MainTest(unittest.TestCase):
    def run_main(self, folder: str, event_text: str | None, name: str | None = "push") -> tuple[int, str]:
        """(exit code, what was added to $GITHUB_OUTPUT)."""
        event_file, output = Path(folder) / "event.json", Path(folder) / "output"
        output.write_text("earlier=1\n", encoding="utf-8")
        env = {"GITHUB_EVENT_PATH": str(event_file), "GITHUB_OUTPUT": str(output)}
        if name is not None:
            env["GITHUB_EVENT_NAME"] = name
        if event_text is not None:
            event_file.write_text(event_text, encoding="utf-8")
        with mock.patch.dict(os.environ, env), contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            if name is None:
                os.environ.pop("GITHUB_EVENT_NAME", None)
            code = scope.main()
        text = output.read_text(encoding="utf-8")
        self.assertTrue(text.startswith("earlier=1\n"))
        return code, text.removeprefix("earlier=1\n")

    def test_writes_the_answer(self):
        with tempfile.TemporaryDirectory() as folder:
            self.assertEqual(self.run_main(folder, "{}"), (0, "docs_only=false\n"))
            with mock.patch.object(scope, "decide", return_value=(True, "a reason")):
                self.assertEqual(self.run_main(folder, "{}", "pull_request"), (0, "docs_only=true\n"))

    def test_an_error_fails_without_an_answer(self):
        git_error = subprocess.CalledProcessError(128, ["git"])
        with tempfile.TemporaryDirectory() as folder:
            self.assertEqual(self.run_main(folder, None), (1, ""))
        with tempfile.TemporaryDirectory() as folder:
            self.assertEqual(self.run_main(folder, "not JSON"), (1, ""))
            self.assertEqual(self.run_main(folder, "{}", None), (1, ""))
            # Without git: an incomplete event is an error whatever is checked out.
            with mock.patch.object(scope, "_git", return_value=b"1 2"):
                for text in ("{}", "[]", '{"pull_request": null}', '{"pull_request": {"base": {"ref": "main"}}}',
                             '{"pull_request": {"base": {"ref": "other"}}}', '{"pull_request": {"head": {"sha": "2"}}}'):
                    self.assertEqual(self.run_main(folder, text, "pull_request"), (1, ""), text)
            with mock.patch.object(scope, "_git", side_effect=git_error):
                self.assertEqual(self.run_main(folder, json.dumps(event("1" * 40)), "pull_request"), (1, ""))

    def test_unexpected_git_output_is_an_error(self):
        with mock.patch.object(scope, "_git", return_value=b""):
            self.assertEqual(scope.changes(REPO, "old", "new"), [])  # No change is an ordinary answer.
        for output in (b":100644 100644 a b M\0docs/plan.md", b":100644 100644 a b M\0", b"100644 100644 a b M\0x\0",
                       b":100644 a b M\0docs/plan.md\0"):
            with self.subTest(output=output), mock.patch.object(scope, "_git", return_value=output):
                self.assertRaises(ValueError, scope.changes, REPO, "old", "new")


class WorkflowTest(unittest.TestCase):
    """The workflow is read as lines, because Python has no YAML reader. It must keep its current indentation."""

    REQUIRED = {"90% line coverage", "Contributor setup (macos-15)", "Contributor setup (ubuntu-24.04)",
                "Static analysis (1 of 2)", "Static analysis (2 of 2)",
                "Tracker loaded-state oracle", "build (macos-15)", "build (ubuntu-24.04)", "build (windows-2025)"}
    SKIPPED = "steps.scope.outputs.docs_only != 'true'"
    DOCUMENTATION = "steps.scope.outputs.docs_only == 'true'"
    ALWAYS = {"Check text encoding and locale-dependent APIs"}
    BEFORE = ("actions/checkout@", "actions/setup-python@", "Load toolchain pins")

    def setUp(self):
        text = WORKFLOW.read_text(encoding="utf-8")
        parts = re.split(r"(?m)^  ([a-z-]+):\n", text.split("\njobs:\n", 1)[1])
        self.jobs = dict(zip(parts[1::2], parts[2::2], strict=True))

    @staticmethod
    def steps(job: str) -> list[str]:
        return re.split(r"(?m)^      - ", job.split("    steps:\n", 1)[1])[1:]

    @staticmethod
    def condition(step: str) -> str:
        """A step's `if`, with the lines of a folded one joined."""
        found = re.findall(r"(?m)^        if: (?:>-\n((?:          .*\n)+)|(.*)$)", "        " + step)
        if not found:
            return ""
        assert len(found) == 1, step
        return " ".join((found[0][0] or found[0][1]).split())

    def test_the_required_names_are_the_jobs(self):
        # A job that is not named here needs a decision: should it be required, and what does it do for documentation?
        names = set()
        for key, job in self.jobs.items():
            header = job.split("    steps:\n", 1)[0]
            name = re.search(r"(?m)^    name: (.+)$", header)
            matrix = re.search(r"(?m)^        (os|part): \[(.+)\]$", header)
            title = name.group(1) if name else key
            if matrix is None:
                names.add(title)
            else:
                value = f"${{{{ matrix.{matrix.group(1)} }}}}"
                title = title if name else f"{key} ({value})"
                names |= {title.replace(value, entry.strip()) for entry in matrix.group(2).split(",")}
        self.assertEqual(names, self.REQUIRED)

    def test_the_parts_of_the_analysis_cover_every_file(self):
        job = self.jobs["analysis"]
        parts = [part.strip() for part in re.search(r"(?m)^        part: \[(.+)\]$", job).group(1).split(",")]
        self.assertEqual(parts, [str(part) for part in range(1, len(parts) + 1)])
        self.assertIn(f"Static analysis (${{{{ matrix.part }}}} of {len(parts)})\n", job)
        self.assertIn(f"awk 'NR % {len(parts)} == ${{{{ matrix.part }}}} % {len(parts)}' ", job)
        self.assertIn("git ls-files -- 'src/*.cpp' 'tests/*.cpp' 'benchmarks/*.cpp' | sort > all-sources.txt\n", job)

    def test_no_job_can_be_skipped_or_ignored(self):
        # GitHub reports a job that its own `if` skips as passed, and a skipped matrix under another name.
        for key, job in self.jobs.items():
            header = job.split("    steps:\n", 1)[0]
            self.assertNotRegex(header, r"(?m)^    if:", key)
            self.assertNotIn("continue-on-error", job, key)

    def test_pull_requests_have_no_path_filter(self):
        # A workflow that a path filter skips never reports its required checks.
        triggers = WORKFLOW.read_text(encoding="utf-8").split("\njobs:\n", 1)[0]
        self.assertNotIn("paths", triggers)
        self.assertIn("\n  pull_request:\n\n", triggers)

    def test_every_job_decides_before_its_long_steps(self):
        for key, job in self.jobs.items():
            with self.subTest(key):
                steps = self.steps(job)
                self.assertTrue(steps[0].startswith("uses: actions/checkout@"), steps[0])
                self.assertRegex(steps[0], r"\n        with:\n          fetch-depth: 2\b")
                at = [i for i, step in enumerate(steps) if "\n        id: scope\n" in step]
                self.assertEqual(len(at), 1)
                self.assertRegex(steps[at[0]], r"\n        run: python3? -I -X utf8 tools/ci_scope\.py\n")
                self.assertEqual(self.condition(steps[at[0]]), "")
                for step in steps[:at[0]]:
                    self.assertTrue(any(allowed in step.split("\n", 1)[0] for allowed in self.BEFORE), step)

    def test_every_later_step_has_the_condition(self):
        only_documentation = []
        for key, job in self.jobs.items():
            steps = self.steps(job)
            at = next(i for i, step in enumerate(steps) if "\n        id: scope\n" in step)
            for step in steps[at + 1:]:
                title = step.split("\n", 1)[0].removeprefix("name: ")
                with self.subTest(job=key, step=title):
                    condition = self.condition(step)
                    # Joined only by "and", so this part alone decides for documentation.
                    self.assertNotIn("||", condition)
                    parts = condition.split(" && ")
                    if title in self.ALWAYS:
                        self.assertNotIn("scope", condition)
                    elif self.DOCUMENTATION in parts:
                        only_documentation.append((key, title))
                    else:
                        self.assertEqual(parts.count(self.SKIPPED), 1, condition)
        self.assertEqual(only_documentation, [("setup", "Check C++ format for a documentation-only change")])


if __name__ == "__main__":
    unittest.main()
