"""Build a desktop Tracker JAR from pinned upstream Tracker and OSP source revisions.

Development/reference tooling only: the result is a candidate reference for post-6.3.5 behavior
(docs/upstream-delta.md, section 5). It is not the pinned validation reference, which stays the official
Tracker 6.3.5 JAR in tests/corpus/manifest.json, and nothing here is needed to build or run MoTrack.

The build is reproducible by construction. Sources are fetched by commit SHA, third-party jars are
checked against the size and SHA-256 in upstream-reference.json, javac receives a sorted file list, and
the JAR is written here (sorted entries, fixed timestamps, stored rather than deflated) so that its bytes
depend only on the sources, the pinned jars and the JDK build. No upstream build script is run:
PACKAGING below restates jarscripts/build-tracker-macosx-jar.xml (targets copy_bin_for_tracker and
tracker_jar) of the pinned Tracker revision.

Run as: python -I -X utf8 tools/reference/build_upstream_reference.py --javac <JDK 17+ javac>
"""

import argparse
import calendar
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[2]
PINS = Path(__file__).resolve().with_name("upstream-reference.json")
DEFAULT_WORK = ROOT / ".dev-tools/tracker-reference/upstream"
SHA = re.compile(r"[0-9a-f]{40}")
MONTHS = ("Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec")
# ZIP's earliest timestamp: entry times carry no information, so two builds cannot differ in them.
ENTRY_TIME = (1980, 1, 1, 0, 0, 0)
JUNK = {".DS_Store", "Thumbs.db"}

# What each upstream tree contributes. `sources` are the top-level src/ packages that are compiled;
# upstream's jar script drops the others (OSP: csm, davidson, debugging, demo, demoJS, test, testing;
# Tracker: test). `resources` are the Eclipse source folders whose non-Java files reach bin/. `excludes`
# are the fileset excludes of copy_bin_for_tracker, relative to bin/ (Ant patterns).
TREES = {
    "osp": {
        "sources": ("javajs", "org", "swingjs"),
        "resources": ("src", "resources"),
        "sparse": ("/src/", "/resources/", "/README*", "/LICENSE*"),
        "excludes": ("test/", "testing/", "csm/", "davidson/", "demo/", "debugging/", "demoJS/", "**/*.zip", "**/*.mp4",
                     "*.xml", "*.txt"),
    },
    "tracker": {
        "sources": ("org",),
        "resources": ("src", "resources"),
        "sparse": ("/src/", "/resources/", "/jarscripts/", "/README*", "/LICENSE*"),
        "excludes": ("test/", "**/*.zip", "*.xml", "*.prefs", "*.txt"),
    },
}
# The <jar> includes/excludes and manifest of upstream's default target, tracker_jar.
JAR_INCLUDES = ("**/epsgraphics/", "**/controls/", "**/javajs/", "**/js/", "**/analysis/", "**/display/", "**/desktop/",
                "**/ejs/EjsRes.class", "**/frames/ImageFrame*", "**/numerics/", "**/tools/", "**/media/", "**/tracker/",
                "**/ES6/", "**/opensourcephysics/resources/")
JAR_EXCLUDES = ("**/html/", "**/*.zip", "**/*.mp4")
MAIN_CLASS = "org.opensourcephysics.cabrillo.tracker.Tracker"
CLASS_PATH = (". javacv.jar javacpp.jar javacpp-macosx-arm64.jar javacpp-macosx-x86_64.jar ffmpeg.jar "
              "ffmpeg-macosx-arm64.jar ffmpeg-macosx-x86_64.jar opencv.jar opencv-macosx-arm64.jar "
              "opencv-macosx-x86_64.jar openblas.jar openblas-macosx-arm64.jar openblas-macosx-x86_64.jar "
              "xuggle-xuggler-server-all.jar")


def load_pins(path=PINS):
    pins = json.loads(path.read_text(encoding="utf-8"))
    names = set()
    for dependency in pins["compile_dependencies"]:
        name, source = dependency["file"], dependency["path"]
        if (not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*\.jar", name) or name in names
                or not re.fullmatch(r"libraries/[A-Za-z0-9][A-Za-z0-9._-]*\.jar", source)
                or type(dependency["bytes"]) is not int or dependency["bytes"] <= 0
                or not re.fullmatch(r"[0-9a-f]{64}", dependency["sha256"])):
            raise ValueError(f"Invalid compile dependency pin: {name}")
        names.add(name)
    for tree in ("tracker", "osp"):
        require_sha(pins[tree]["revision"])
        if not pins[tree]["repository"].startswith("https://github.com/OpenSourcePhysics/"):
            raise ValueError(f"Unexpected {tree} repository")
    return pins


def require_sha(value):
    """Only a full commit SHA pins a source tree; branch names and abbreviations move or collide."""
    if not isinstance(value, str) or not SHA.fullmatch(value):
        raise ValueError(f"Not a full 40-digit lowercase commit SHA: {value!r}")
    return value


def ant_match(pattern, path):
    """Ant fileset matching for the patterns used above: `/`-separated, `**` spans directories, a
    trailing `/` means everything below, and names are case-sensitive."""
    if pattern.endswith("/"):
        pattern += "**"
    return _match(pattern.split("/"), path.split("/"))


def _match(pattern, parts):
    if not pattern:
        return not parts
    if pattern[0] == "**":
        return any(_match(pattern[1:], parts[index:]) for index in range(len(parts) + 1))
    return bool(parts) and fnmatch.fnmatchcase(parts[0], pattern[0]) and _match(pattern[1:], parts[1:])


def selected(path, bin_excludes):
    """Whether bin/-relative `path` of one tree ends up in the JAR."""
    return (path.rsplit("/", 1)[-1] not in JUNK
            and not any(ant_match(pattern, path) for pattern in bin_excludes)
            and any(ant_match(pattern, path) for pattern in JAR_INCLUDES)
            and not any(ant_match(pattern, path) for pattern in JAR_EXCLUDES))


def build_date(commit_time):
    """Upstream's manifest Build-Date format (`MMM dd yyyy`), taken from the Tracker commit in UTC."""
    moment = time.gmtime(commit_time)
    return f"{MONTHS[moment.tm_mon - 1]} {moment.tm_mday:02d} {moment.tm_year}"


def manifest_bytes(attributes):
    """A JAR manifest main section: CRLF lines of at most 72 bytes with one-space continuations."""
    lines = []
    for name, value in attributes:
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]*", name) or "\n" in value or "\r" in value:
            raise ValueError(f"Invalid manifest attribute: {name}")
        data = f"{name}: {value}".encode("utf-8")
        lines.append(data[:72])
        lines.extend(b" " + data[index:index + 71] for index in range(72, len(data), 71))
    return b"\r\n".join(lines) + b"\r\n\r\n"


def manifest_attributes(tracker_sha, osp_sha, commit_time, javac_version):
    return [("Manifest-Version", "1.0"),
            ("Created-By", f"MoTrack tools/reference/build_upstream_reference.py ({javac_version})"),
            ("Built-By", "source-built development reference; not an upstream release"),
            ("Build-Date", build_date(commit_time)),
            ("Main-Class", MAIN_CLASS),
            ("Class-Path", CLASS_PATH),
            ("permissions", "all-permissions"),
            ("Tracker-Source-Revision", tracker_sha),
            ("OSP-Source-Revision", osp_sha)]


def write_jar(path, manifest, entries):
    """Write `entries` ({jar path: file}) after the manifest: sorted, with their directories, fixed
    timestamps and no compression (so the bytes do not depend on the zlib build)."""
    names = dict(entries)
    for name in entries:
        if name.startswith("/") or ".." in name.split("/") or name.upper().startswith("META-INF/"):
            raise ValueError(f"Unexpected JAR entry: {name}")
        parts = name.split("/")[:-1]
        for depth in range(1, len(parts) + 1):
            names.setdefault("/".join(parts[:depth]) + "/", None)
    path.parent.mkdir(parents=True, exist_ok=True)
    pending = path.with_name(path.name + ".part")
    with zipfile.ZipFile(pending, "w", zipfile.ZIP_STORED) as archive:
        for name, data in (("META-INF/", None), ("META-INF/MANIFEST.MF", manifest)):
            _write_entry(archive, name, data)
        for name in sorted(names):
            _write_entry(archive, name, None if names[name] is None else Path(names[name]).read_bytes())
    pending.replace(path)


def _write_entry(archive, name, data):
    info = zipfile.ZipInfo(name, ENTRY_TIME)
    info.create_system = 3
    info.external_attr = (0o40755 << 16 | 0x10) if data is None else (0o100644 << 16)
    info.compress_type = zipfile.ZIP_STORED
    archive.writestr(info, b"" if data is None else data)


def file_digest(path):
    digest = hashlib.sha256()
    size = 0
    with path.open("rb") as stream:
        while block := stream.read(1 << 16):
            digest.update(block)
            size += len(block)
    return size, digest.hexdigest()


def verify_dependency(path, dependency):
    if not path.is_file() or file_digest(path) != (dependency["bytes"], dependency["sha256"]):
        raise ValueError(f"Missing or unexpected dependency {path}; it was left untouched")


def jar_differences(first, second):
    """Entry-level differences between two JARs: (only in first, only in second, different content)."""
    with zipfile.ZipFile(first) as one, zipfile.ZipFile(second) as two:
        left = {info.filename: info.CRC for info in one.infolist() if not info.is_dir()}
        right = {info.filename: info.CRC for info in two.infolist() if not info.is_dir()}
    return (sorted(left.keys() - right.keys()), sorted(right.keys() - left.keys()),
            sorted(name for name in left.keys() & right.keys() if left[name] != right[name]))


def staged_entries(trees, classes):
    """({jar path: file}, shadowed paths) from each tree's classes and resource folders, filtered as upstream does.

    Within a tree the first folder wins, as in Eclipse, which does not copy a duplicate resource from a
    later source folder (OSP keeps older copies of some src/ resources under resources/). The shadowed
    copies that differ are returned. The same path from both trees is an error unless the bytes agree.
    """
    entries = {}
    shadowed = []
    for name, tree in trees.items():
        own = {}
        candidates = [(classes[name], lambda path: path.suffix == ".class")]
        candidates += [(tree / folder, lambda path: path.suffix != ".java") for folder in TREES[name]["resources"]]
        for base, wanted in candidates:
            for file in sorted(base.rglob("*")):
                relative = file.relative_to(base).as_posix()
                if file.is_symlink():
                    raise ValueError(f"Refusing a symbolic link in an upstream tree: {file}")
                if not file.is_file() or not wanted(file) or not selected(relative, TREES[name]["excludes"]):
                    continue
                if relative in own:
                    if own[relative].read_bytes() != file.read_bytes():
                        shadowed.append(f"{name}/{file.relative_to(tree).as_posix()}")
                    continue
                own[relative] = file
        for relative, file in own.items():
            if relative in entries and entries[relative].read_bytes() != file.read_bytes():
                raise ValueError(f"Conflicting sources for JAR entry {relative}: {entries[relative]} and {file}")
            entries.setdefault(relative, file)
    return entries, shadowed


def git(tree, *arguments, timeout=900):
    """git for an untrusted upstream tree: no user or system configuration, hooks, prompts or credentials."""
    environment = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
    environment.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, GIT_TERMINAL_PROMPT="0")
    result = subprocess.run(["git", "-c", "core.hooksPath=" + os.devnull, "-c", "protocol.file.allow=never",
                             "-c", "core.symlinks=false", "-c", "credential.helper=", "-C", str(tree), *arguments],
                            env=environment, capture_output=True, text=True, encoding="utf-8", errors="replace",
                            timeout=timeout)
    if result.returncode:
        raise ValueError(f"git {' '.join(arguments[:2])} failed in {tree}:\n{result.stderr[-2000:]}")
    return result.stdout


def fetch_tree(tree, repository, revision, sparse):
    """A sparse, blobless checkout of exactly `revision`; local changes to tracked files are refused."""
    tree.mkdir(parents=True, exist_ok=True)
    if not (tree / ".git").exists():
        git(tree, "init", "--quiet")
        git(tree, "remote", "add", "origin", repository)
    git(tree, "config", "remote.origin.promisor", "true")
    git(tree, "config", "remote.origin.partialclonefilter", "blob:none")
    git(tree, "sparse-checkout", "set", "--no-cone", *sparse)
    try:
        git(tree, "cat-file", "-e", revision + "^{commit}")
    except ValueError:
        git(tree, "fetch", "--quiet", "--depth", "1", "--filter=blob:none", "origin", revision)
    git(tree, "checkout", "--quiet", "--detach", "--force", revision)
    if git(tree, "rev-parse", "HEAD").strip() != revision:
        raise ValueError(f"{tree} is not at {revision}")
    if git(tree, "status", "--porcelain", "--untracked-files=all").strip():
        raise ValueError(f"{tree} has local changes or untracked files; remove it and fetch again")
    return int(git(tree, "show", "--no-patch", "--format=%ct", "HEAD").strip())


def fetch_dependency(path, url, dependency):
    if path.exists():
        verify_dependency(path, dependency)
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    pending = path.with_name(path.name + ".part")
    try:
        request = urllib.request.Request(url, headers={"User-Agent": "reference-build/1"})
        with urllib.request.urlopen(request, timeout=60) as response, pending.open("wb") as output:
            if not response.geturl().startswith("https://"):
                raise ValueError("Dependency download redirected away from HTTPS")
            remaining = dependency["bytes"]
            while block := response.read(min(1 << 16, remaining + 1)):
                remaining -= len(block)
                if remaining < 0:
                    raise ValueError(f"{dependency['file']} exceeds its pinned size")
                output.write(block)
        verify_dependency(pending, dependency)
        pending.replace(path)
    finally:
        pending.unlink(missing_ok=True)


def tool_version(javac):
    result = subprocess.run([str(javac), "-J-XshowSettings:properties", "-version"], capture_output=True, text=True,
                            encoding="utf-8", errors="replace", timeout=60)
    if result.returncode:
        raise ValueError(f"{javac} -version failed:\n{result.stderr[-2000:]}")
    runtime = re.search(r"java\.runtime\.version = (\S+)", result.stdout + result.stderr)
    vendor = re.search(r"java\.vendor = (.+)", result.stdout + result.stderr)
    if not runtime:
        raise ValueError("Could not read the JDK runtime version")
    return f"{runtime.group(1)} ({vendor.group(1).strip() if vendor else 'unknown vendor'})"


def compile_tree(javac, release, sources, classpath, output, scratch):
    """One javac run over a sorted, explicit file list; nothing is found through a source path."""
    if output.exists():
        shutil.rmtree(output)
    output.mkdir(parents=True)
    empty = scratch / "empty-sourcepath"
    empty.mkdir(parents=True, exist_ok=True)
    files = sorted(file.as_posix() for base in sources for file in base.rglob("*.java"))
    if not files or any('"' in file or "\n" in file for file in files):
        raise ValueError("No sources, or a source path that an argument file cannot carry")
    listing = scratch / (output.name + ".sources")
    listing.write_text("".join(f'"{file}"\n' for file in files), encoding="utf-8")
    command = [str(javac), "--release", str(release), "-encoding", "UTF-8", "-g", "-nowarn", "-Xlint:none",
               "-proc:none", "-implicit:none", "-sourcepath", str(empty), "-d", str(output)]
    if classpath:
        command += ["-classpath", os.pathsep.join(map(str, classpath))]
    result = subprocess.run([*command, "@" + str(listing)], capture_output=True, text=True, encoding="utf-8",
                            errors="replace", timeout=900)
    if result.returncode:
        raise ValueError(f"javac failed ({result.returncode}) for {output.name}:\n{(result.stdout + result.stderr)[-6000:]}")
    return len(files)


def build(javac, release, trees, libraries, scratch, jar, manifest):
    classes = {name: scratch / f"classes-{name}" for name in trees}
    counts = {}
    counts["osp"] = compile_tree(javac, release, [trees["osp"] / "src" / package for package in TREES["osp"]["sources"]],
                                 [], classes["osp"], scratch)
    counts["tracker"] = compile_tree(javac, release,
                                     [trees["tracker"] / "src" / package for package in TREES["tracker"]["sources"]],
                                     [classes["osp"], *libraries], classes["tracker"], scratch)
    entries, shadowed = staged_entries(trees, classes)
    write_jar(jar, manifest, entries)
    return counts, entries, shadowed


def main():
    pins = load_pins()
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--tracker-sha", default=pins["tracker"]["revision"], help="Tracker commit (default: the recorded candidate)")
    parser.add_argument("--osp-sha", default=pins["osp"]["revision"], help="OSP commit (default: the recorded candidate)")
    parser.add_argument("--work", type=Path, default=DEFAULT_WORK, help="Ignored working area for sources, jars and output")
    parser.add_argument("--javac", default="javac", help="javac of a JDK 17 or later")
    parser.add_argument("--check-reproducible", action="store_true", help="Build twice in different directories and compare")
    parser.add_argument("--compare-jar", type=Path, help="Also list entry differences from this JAR")
    args = parser.parse_args()
    tracker_sha, osp_sha = require_sha(args.tracker_sha), require_sha(args.osp_sha)
    work = args.work.resolve()
    javac = shutil.which(args.javac)
    if javac is None:
        raise ValueError(f"javac not found: {args.javac}")
    javac_version = tool_version(javac)

    trees = {"tracker": work / "tracker", "osp": work / "osp"}
    commit_time = fetch_tree(trees["tracker"], pins["tracker"]["repository"], tracker_sha, TREES["tracker"]["sparse"])
    fetch_tree(trees["osp"], pins["osp"]["repository"], osp_sha, TREES["osp"]["sparse"])
    raw = pins["tracker"]["repository"].replace("https://github.com/", "https://raw.githubusercontent.com/")
    libraries = []
    for dependency in pins["compile_dependencies"]:
        libraries.append(work / "libraries" / dependency["file"])
        fetch_dependency(libraries[-1], f"{raw}/{tracker_sha}/{dependency['path']}", dependency)

    manifest = manifest_bytes(manifest_attributes(tracker_sha, osp_sha, commit_time, javac_version))
    jar = work / f"tracker-swingjs-{tracker_sha[:12]}-osp-{osp_sha[:12]}.jar"
    counts, entries, shadowed = build(javac, pins["java_release"], trees, libraries, work / "build", jar, manifest)
    size, digest = file_digest(jar)
    report = {
        "jar": str(jar), "bytes": size, "sha256": digest,
        "tracker_revision": tracker_sha, "osp_revision": osp_sha,
        "jdk": javac_version, "java_release": pins["java_release"],
        "compiled_sources": counts,
        "entries": len(entries), "classes": sum(name.endswith(".class") for name in entries),
        "shadowed_resources": shadowed,
        "compile_dependencies": [{key: item[key] for key in ("file", "bytes", "sha256")} for item in pins["compile_dependencies"]],
    }
    if args.check_reproducible:
        second = work / "build-second" / "nested" / jar.name
        build(javac, pins["java_release"], trees, libraries, second.parent, second, manifest)
        identical = file_digest(second) == (size, digest)
        report["reproducible"] = identical
        if not identical:
            report["rebuild_differences"] = dict(zip(("only_first", "only_second", "content"), jar_differences(jar, second)))
    if args.compare_jar:
        only_built, only_other, content = jar_differences(jar, args.compare_jar)
        report["compared_with"] = {"jar": str(args.compare_jar), "only_built": only_built, "only_other": only_other,
                                   "different_content": len(content)}
    jar.with_name(jar.name + ".json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    if report.get("reproducible") is False:
        raise SystemExit("The second build differs from the first")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.TimeoutExpired, zipfile.BadZipFile) as error:
        raise SystemExit(str(error)) from error
