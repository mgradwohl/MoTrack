"""CTest check: a test program leaves nothing in the temporary directory when it finishes (#340).

Usage: temp_cleanup_check.py probe <motrack_corpus_probe> <fixtures directory>
       temp_cleanup_check.py command <program> [arguments...]

Each run gets a private temporary directory through TMP, TEMP and TMPDIR, and that directory must be empty when
the process has exited. A check of a run that never creates a temporary file proves nothing, so every run that
is expected to succeed is repeated as a control with the three variables naming a regular file, where no
directory can be created whoever runs the test: the control must fail, which shows that the run depends on the
temporary directory.

`probe` runs the corpus probe's modes that create a temporary directory: a native save, a save of an input it
refuses, opening an archive and opening a file that is not an archive. `command` runs one program that is
expected to succeed. A process that is killed or aborts cannot clean up; this check is about runs that finish.
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

# CTest's limit for these tests (CMakeLists.txt) allows every run of a mode to take this long.
RUN_SECONDS = 60
# The probe reports a refusal (a ProjectError) with this exit status; anything else nonzero is a crash.
REFUSED = 1


def run(program, arguments, scratch, temporary):
    """Run the program with `temporary` as its temporary directory.

    Returns its exit status (None if it hung) and the end of what it wrote to stderr.
    """
    environment = dict(os.environ, TMP=str(temporary), TEMP=str(temporary), TMPDIR=str(temporary), QT_QPA_PLATFORM="offscreen")
    try:
        completed = subprocess.run([str(program), *arguments], cwd=scratch, env=environment, capture_output=True,
                                   timeout=RUN_SECONDS)
    except subprocess.TimeoutExpired:
        return None, ""
    return completed.returncode, completed.stderr.decode("utf-8", errors="replace").strip()[-600:]


def status(code):
    return "none (timed out)" if code is None else str(code)


def check(label, program, arguments, expected, scratch):
    """Return the failures of one run: its exit status, what it left behind, and its control run."""
    failures = []
    with tempfile.TemporaryDirectory(prefix="motrack-temp-check-") as private:
        code, errors = run(program, arguments, scratch, private)
        left = sorted(entry.name for entry in Path(private).iterdir())
    if code != expected:
        failures.append(f"{label}: exit status {status(code)}, expected {expected}" + (f": {errors}" if errors else ""))
    if left:
        failures.append(f"{label}: left {len(left)} entries in the temporary directory: {', '.join(left[:5])}")
    if expected == 0:
        with tempfile.TemporaryDirectory(prefix="motrack-temp-check-") as holder:
            not_a_directory = Path(holder) / "file"
            not_a_directory.write_bytes(b"")
            control, _ = run(program, arguments, scratch, not_a_directory)
        if control == 0:
            failures.append(f"{label}: succeeds without a temporary directory, so this run cannot show a leftover")
        elif control is None:
            failures.append(f"{label}: the control run without a temporary directory timed out")
    return failures


def check_probe(probe, fixtures):
    failures = []
    with tempfile.TemporaryDirectory(prefix="motrack-temp-check-out-") as scratch:
        out = Path(scratch)
        refused = out / "not a project.trk"
        refused.write_text("this is not a Tracker file\n", encoding="utf-8")
        not_an_archive = out / "not an archive.trz"
        not_an_archive.write_bytes(b"PK\x03\x04 truncated")
        # (label, arguments, expected exit status). A project in an archive is extracted to a temporary directory. A file
        # that is not an archive may be refused before or after extraction starts.
        saved = out / "saved"
        saved.mkdir()
        cases = [
            ("saving a project", ["--native-save", "7", "unedited", str(fixtures / "archive.trz"), str(saved), str(out / "saved.json")], 0),
            ("saving a refused input", ["--native-save", "7", "unedited", str(refused), str(saved), str(out / "refused.json")], REFUSED),
            ("opening an archive", ["--open", str(fixtures / "archive.trz"), str(out / "open.json")], 0),
            ("opening a refused archive", ["--open", str(not_an_archive), str(out / "refused.json")], REFUSED),
        ]
        for label, arguments, expected in cases:
            failures += check(label, probe, arguments, expected, scratch)
    return failures


def check_command(program, arguments):
    with tempfile.TemporaryDirectory(prefix="motrack-temp-check-out-") as scratch:
        return check(Path(program).name, program, arguments, 0, scratch)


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
