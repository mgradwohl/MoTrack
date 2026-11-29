"""CTest check: a test program leaves nothing in the temporary directory when it finishes (#340).

Usage: temp_cleanup_check.py probe <motrack_corpus_probe> <fixtures directory>
       temp_cleanup_check.py command <program> [arguments...]

Each run gets a private temporary directory through TMP, TEMP and TMPDIR, and that directory must be empty when
the process has exited. `probe` runs the corpus probe on accepted inputs, an archive, refused inputs and no
arguments. `command` runs one program that is expected to succeed. A process that is killed cannot clean up;
this check is about runs that finish.
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def run(program, arguments, scratch):
    """Run the program with a private temporary directory; return its exit code and what it left there."""
    with tempfile.TemporaryDirectory(prefix="motrack-probe-temp-") as private:
        environment = dict(os.environ, TMP=private, TEMP=private, TMPDIR=private, QT_QPA_PLATFORM="offscreen")
        completed = subprocess.run([str(program), *arguments], cwd=scratch, env=environment, capture_output=True, timeout=300)
        return completed.returncode, sorted(entry.name for entry in Path(private).iterdir())


def left_behind(label, left):
    return f"{label}: left {len(left)} entries in the temporary directory: {', '.join(left[:5])}"


def check_command(program, program_arguments):
    with tempfile.TemporaryDirectory(prefix="motrack-temp-check-") as scratch:
        code, left = run(program, program_arguments, scratch)
    label = Path(program).name
    failures = [f"{label}: exit code {code}, expected success"] if code != 0 else []
    return failures + ([left_behind(label, left)] if left else [])


def check_probe(probe, fixtures):
    failures = []
    with tempfile.TemporaryDirectory(prefix="motrack-probe-out-") as scratch:
        out = Path(scratch)
        refused = out / "not a project.trk"
        refused.write_text("this is not a Tracker file\n", encoding="utf-8")
        # (label, arguments, whether the probe is expected to succeed)
        cases = [
            ("state of a project", ["--state", str(fixtures / "point-mass.trk"), str(out / "state.json")], True),
            ("references of a project", ["--references", str(fixtures / "point-mass.trk"), str(out / "references.json")], True),
            ("opening an archive", ["--open", str(fixtures / "archive.trz"), str(out / "open.json")], True),
            ("a refused input", ["--state", str(refused), str(out / "refused.json")], False),
            ("a refused archive", ["--open", str(refused.with_suffix(".trz")), str(out / "refused-open.json")], False),
            ("no arguments", [], False),
        ]
        refused.with_suffix(".trz").write_bytes(b"PK\x03\x04 truncated")
        for label, probe_arguments, succeeds in cases:
            code, left = run(probe, probe_arguments, scratch)
            if (code == 0) != succeeds:
                failures.append(f"{label}: exit code {code}, expected {'success' if succeeds else 'a refusal'}")
            if left:
                failures.append(left_behind(label, left))
    return failures


def main(arguments):
    if len(arguments) == 4 and arguments[1] == "probe":
        failures = check_probe(Path(arguments[2]), Path(arguments[3]))
    elif len(arguments) >= 3 and arguments[1] == "command":
        failures = check_command(arguments[2], arguments[3:])
    else:
        print(__doc__)
        return 2
    for failure in failures:
        print("temp_cleanup_check:", failure)
    if not failures:
        print("temp_cleanup_check: nothing was left in the temporary directory")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
