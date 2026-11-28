"""Run MoTrack's reference harness (tools/corpus.py) against another Tracker JAR, without recording.

Exploration tooling for a source-built upstream JAR (build_upstream_reference.py; docs/upstream-delta.md,
section 5). It answers "what differs from the pinned Tracker 6.3.5 results?" and never changes them:
tools/corpus.py, tests/corpus/manifest.json and the committed baselines are only read, and nothing is
recorded. The pinned runs of corpus.py are unaffected.

How one run is redirected, all in memory or in the ignored work directory:
- the manifest's reference entry names the given JAR (size and SHA-256 computed here);
- a separate cache directory holds that JAR and links to the pinned cache's fixtures/ and runtime/;
- the Java harness programs are run from copies in which `OSPRuntime.VERSION` is replaced by the pinned
  version literal, because every program refuses a JAR whose version string is not exactly "6.3.5" and
  the baselines carry that label. Reports written under the work directory therefore say 6.3.5; the
  JAR's own version is printed first and in the summary;
- for a JAR of another version, ADAPTATIONS below are applied to those copies.

Run as: python -I -X utf8 tools/reference/run_upstream_reference.py --jar <JAR> --java <JDK 17+ java> COMMAND...
"""

import argparse
import copy
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[2]
JAVA_SOURCES = ROOT / "tools/reference"
# Session cases read sibling cases from the manifest and the state oracle checks the whole committed dump
# set, so both always run over every case; only the XML/coordinate `reference` path can take a subset.
WHOLE_COMMANDS = ("session", "state-oracle")
MAX_LISTED = 40
# Harness programs that reach into Tracker/OSP internals which changed after 6.3.5. Each (program, old,
# new) is applied to the scratch copy only for a JAR whose version is not the pinned one; without them the
# program does not compile or load, which is harness drift rather than a difference in results.
ADAPTATIONS = (
    # OSP renamed the nested DatasetCurveFitter.NumberField to DCFNumberField.
    ("FitOracle.java", 'FITTER.getName() + "$NumberField"', 'FITTER.getName() + "$DCFNumberField"'),
    # TrackerPanel(boolean) is gone; the constructor is never run (instances come from Unsafe.allocateInstance).
    ("SamplingOracle.java", "super(true);", "super(null, null);"),
)


def differences(expected, actual, tolerance, location="", limit=MAX_LISTED):
    """Every leaf where two JSON documents differ, with corpus.py's comparison rules (floats within the
    tolerance, everything else exact), instead of only the first one. At most `limit` are returned."""
    found = []

    def visit(want, got, where):
        if len(found) >= limit:
            return
        if isinstance(want, dict) and isinstance(got, dict):
            for key in sorted(want.keys() | got.keys()):
                if key not in got:
                    found.append(f"{where}.{key}: missing")
                elif key not in want:
                    found.append(f"{where}.{key}: unexpected {json.dumps(got[key])[:80]}")
                else:
                    visit(want[key], got[key], f"{where}.{key}")
        elif isinstance(want, list) and isinstance(got, list):
            if len(want) != len(got):
                found.append(f"{where}: {len(want)} items expected, {len(got)} found")
            for index, (one, two) in enumerate(zip(want, got)):
                visit(one, two, f"{where}[{index}]")
        elif type(want) is float and type(got) in {int, float}:
            if not (math.isfinite(got) and math.isclose(want, got, rel_tol=tolerance["relative"], abs_tol=tolerance["absolute"])):
                found.append(f"{where}: expected {want!r}, got {got!r}")
        elif type(want) is int and type(got) in {int, float}:
            if want != got:
                found.append(f"{where}: expected {want!r}, got {got!r}")
        elif type(want) is not type(got) or want != got:
            found.append(f"{where}: expected {json.dumps(want)[:80]}, got {json.dumps(got)[:80]}")

    visit(expected, actual, location)
    return found[:limit]


def neutralized(source, version):
    """A harness program whose reads of OSPRuntime.VERSION are the pinned version literal."""
    if not re.fullmatch(r"[0-9.]+", version):
        raise ValueError("Unexpected pinned version")
    return re.sub(r"\bOSPRuntime\.VERSION\b", f'"{version}"', source)


def adapted(name, source, adaptations=ADAPTATIONS):
    """`source` with the adaptations for program `name`; each must apply exactly once."""
    for program, old, new in adaptations:
        if program == name:
            if source.count(old) != 1:
                raise ValueError(f"Adaptation for {name} no longer applies: {old}")
            source = source.replace(old, new)
    return source


def redirected(command, copies):
    """`command` with each harness program under tools/reference replaced by its neutralized copy."""
    result = []
    for argument in command:
        path = Path(str(argument))
        if path.suffix == ".java" and path.is_absolute() and path.parent == JAVA_SOURCES:
            argument = type(argument)(copies / path.name)
        result.append(argument)
    return result


def alternate_manifest(manifest, jar_name, size, digest):
    """The pinned manifest with only the reference JAR's identity replaced (version label unchanged)."""
    result = copy.deepcopy(manifest)
    result["reference"].update(file=jar_name, bytes=size, sha256=digest)
    for key in ("url", "source_candidate"):
        result["reference"].pop(key, None)
    return result


def file_digest(path):
    digest = hashlib.sha256()
    size = 0
    with path.open("rb") as stream:
        while block := stream.read(1 << 16):
            digest.update(block)
            size += len(block)
    return size, digest.hexdigest()


def jar_version(java, jar):
    """OSPRuntime.VERSION as compiled into the JAR (javap prints constants without running its code)."""
    javap = Path(shutil.which(java) or java).resolve().with_name("javap")
    result = subprocess.run([str(javap), "-cp", str(jar), "-constants", "org.opensourcephysics.display.OSPRuntime"],
                            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60)
    match = re.search(r'String VERSION = "([^"]*)"', result.stdout)
    if result.returncode or not match:
        raise ValueError(f"Could not read OSPRuntime.VERSION from {jar}:\n{result.stderr[-1000:]}")
    return match.group(1)


def prepare_cache(work, pinned, jar):
    """A cache for corpus.py that holds the given JAR and links to the pinned fixtures and runtime jars."""
    work.mkdir(parents=True, exist_ok=True)
    target = work / jar.name
    if not target.exists() or file_digest(target) != file_digest(jar):
        shutil.copyfile(jar, target)
    for name in ("fixtures", "runtime"):
        link = work / name
        if not (pinned / name).is_dir():
            raise ValueError(f"{pinned / name} is missing; run tools/corpus.py fetch first")
        if not link.exists():
            link.symlink_to(pinned / name, target_is_directory=True)
    return target


def prepare_sources(work, version, adapt):
    copies = work / "java"
    if copies.exists():
        shutil.rmtree(copies)
    copies.mkdir(parents=True)
    for source in sorted(JAVA_SOURCES.glob("*.java")):
        text = neutralized(source.read_text(encoding="utf-8"), version)
        (copies / source.name).write_text(adapted(source.name, text) if adapt else text, encoding="utf-8", newline="\n")
    return copies


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("commands", nargs="+", help="reference, session, state-oracle or a kernel oracle such as ode-oracle")
    parser.add_argument("--jar", type=Path, required=True, help="Tracker JAR to run instead of the pinned one")
    parser.add_argument("--java", default="java", help="java of a JDK 17 or later (javac and javap beside it)")
    parser.add_argument("--pinned-cache", type=Path, default=ROOT / ".dev-tools/tracker-reference",
                        help="Cache already filled by tools/corpus.py fetch")
    parser.add_argument("--work", type=Path, help="Separate cache for this JAR (default: PINNED_CACHE/upstream/harness)")
    parser.add_argument("--case", action="append", help="Limit `reference` to this case ID (repeatable)")
    parser.add_argument("--no-adaptations", action="store_true", help="Run the harness programs without ADAPTATIONS")
    args = parser.parse_intermixed_args()

    sys.path.insert(0, str(ROOT / "tools"))
    import corpus

    unknown = [name for name in args.commands if name not in {"reference", *WHOLE_COMMANDS, *corpus.KERNEL_ORACLES}]
    if unknown:
        parser.error(f"unsupported command(s): {', '.join(unknown)}")
    jar = args.jar.resolve()
    pinned = args.pinned_cache.resolve()
    work = (args.work or pinned / "upstream/harness").resolve()
    manifest = corpus.load_manifest()
    version = jar_version(args.java, jar)
    size, digest = file_digest(jar)
    print(f"JAR under test: {jar.name}, {size} bytes, SHA-256 {digest}, OSPRuntime.VERSION {version!r}")
    print(f"Compared with the committed Tracker {manifest['reference']['version']} baselines; nothing is recorded")
    target = prepare_cache(work, pinned, jar)
    alternate = alternate_manifest(manifest, target.name, size, digest)
    adapt = version != manifest["reference"]["version"] and not args.no_adaptations
    copies = prepare_sources(work, manifest["reference"]["version"], adapt)
    if adapt:
        print("Harness adaptations for changed internals: " + ", ".join(sorted({item[0] for item in ADAPTATIONS})))
    if args.case:
        missing = set(args.case) - {case["id"] for case in manifest["cases"]}
        if missing:
            parser.error(f"unknown case(s): {', '.join(sorted(missing))}")

    pinned_run = corpus.run
    corpus.run = lambda command, **options: pinned_run(redirected(command, copies), **options)
    failures = (OSError, ValueError, KeyError, zipfile.BadZipFile, subprocess.TimeoutExpired)
    summary = {}
    for command in args.commands:
        results = summary.setdefault(command, {})
        if command == "reference":
            for case in alternate["cases"]:
                if args.case and case["id"] not in args.case:
                    continue
                try:
                    corpus.check_cases({**alternate, "cases": [case]}, work, java=args.java)
                    results[case["id"]] = "same"
                except failures as error:
                    detail = [str(error)[-1500:]]
                    report = work / "reports" / (case["id"] + "-java.json")
                    if report.is_file():
                        expected = json.loads(corpus.expected_path(case).read_text(encoding="utf-8"))
                        detail = differences(expected, json.loads(report.read_text(encoding="utf-8")),
                                             manifest["tolerance"], case["id"]) or detail
                    results[case["id"]] = detail
                    print(f"{case['id']}: DIFFERS\n  " + "\n  ".join(detail))
        else:
            try:
                if command == "state-oracle":
                    corpus.check_state_oracle(alternate, work, args.java)
                elif command == "session":
                    corpus.check_sessions(alternate, work, args.java)
                else:
                    getattr(corpus, corpus.KERNEL_ORACLES[command])(alternate, work, args.java)
                results[command] = "same"
            except failures as error:
                results[command] = [str(error)[-20000:]]
                print(f"{command}: DIFFERS\n{results[command][0]}")
    for command, results in summary.items():
        same = sum(result == "same" for result in results.values())
        print(f"{command}: {same} of {len(results)} agree with the Tracker {manifest['reference']['version']} baselines"
              f" (JAR version {version})")
    (work / "summary.json").write_text(json.dumps({"jar": jar.name, "sha256": digest, "version": version, "results": summary},
                                                  indent=2) + "\n", encoding="utf-8")
    if any(result != "same" for results in summary.values() for result in results.values()):
        raise SystemExit(1)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        raise SystemExit(str(error)) from error
