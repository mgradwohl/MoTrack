"""CTest check: the corpus probe leaves nothing in the temporary directory when it finishes (#340).

Usage: probe_temp_cleanup.py <motrack_corpus_probe> <fixtures directory>

Each run of the probe gets a private temporary directory through TMP, TEMP and TMPDIR. Whether the probe accepts
its input, extracts an archive or refuses the input, that directory must be empty when the process has exited.
A process that is killed cannot clean up; this check is about runs that finish.
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def run(probe, arguments, scratch):
    """Run the probe with a private temporary directory; return its exit code and what it left there."""
    with tempfile.TemporaryDirectory(prefix="motrack-probe-temp-") as private:
        environment = dict(os.environ, TMP=private, TEMP=private, TMPDIR=private, QT_QPA_PLATFORM="offscreen")
        completed = subprocess.run([str(probe), *arguments], cwd=scratch, env=environment, capture_output=True, timeout=120)
        return completed.returncode, sorted(entry.name for entry in Path(private).iterdir())


def main(arguments):
    if len(arguments) != 3:
        print(__doc__)
        return 2
    probe, fixtures = Path(arguments[1]), Path(arguments[2])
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
                failures.append(f"{label}: left {len(left)} entries in the temporary directory: {', '.join(left[:5])}")
    for failure in failures:
        print("probe_temp_cleanup:", failure)
    if not failures:
        print("probe_temp_cleanup: the probe left nothing behind in 6 runs (accepted, archive and refused inputs)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
