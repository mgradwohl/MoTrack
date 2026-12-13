"""Checks of reading Tracker files and of saving `.motrack` files, over the reference corpus. Nothing here writes a Tracker file.

`native-check` opens every corpus case as the application does, makes each edit, undoes and redoes it, saves the project
and opens it again. `resave-check` lets MoTrack read what Tracker itself wrote in an earlier `session` run.
"""

import copy
import hashlib
import json
from pathlib import Path
import shutil
import tempfile
import zipfile

import corpus

# The native formats to check: the names that the probe's `--native-save` and `--native-open` know.
NATIVE_FORMATS = ("7",)
UNEDITED = "unedited"

# The edits of each case (tests/corpus_edits.hpp). Every case is also saved without an edit. An edit that the probe knows
# and no case has fails the check, and so does a case here that the manifest does not have.
NATIVE_EDITS = {
    "protractor": ("mass", "marks", "empty-marks", "first-mark", "mass-unit", "time-unit", "clip-timing", "clip-timing-range",
                   "create-mass", "create-empty-mass", "delete-mass", "delete-selected-mass", "delete-all-masses", "name",
                   "unselected-name"),
    "independent-vectors": ("vectors", "empty-vectors", "first-vector", "clip", "clip-boundary", "snap-origin", "snap-vector",
                            "calibration", "length-unit", "create-vector", "create-empty-vector", "delete-vector",
                            "delete-all-vectors", "vector-name"),
    "empty-units": ("mass",),
    "keyed-calibration": ("keyed-calibration",),
    **{f"mixed-calibration-{flags}": ("mixed-calibration",) for flags in range(1, 7)},
    "table-default-format-owners": tuple(corpus.TABLE_DELETION_NAMES),
    "plot-guests": ("delete-plot-owner", "delete-plot-guest", "delete-first-plot-guest", "plot-owner-name", "plot-guest-name"),
    "center-of-mass": ("center-member-name",),
    "attachments": ("attachment-first-name", "attachment-last-name"),
    "model-dependencies": ("model-booster-name",),
    "linked-images": ("media", "media-clip", "media-clip-single"),
    "archived-images": ("media", "media-clip"),
    "multitab-images": ("media", "archive-group", "archive-group-reverse"),
    "linked-movie": ("media", "media-clip", "media-clip-single", "media-calibration"),
    "linked-mov": ("media", "media-clip", "media-clip-single", "media-calibration"),
    "archived-movie": ("media", "media-clip", "media-clip-single", "media-calibration", "archive-group", "archive-group-reverse"),
    **{case: tuple("movie-tracks-" + scenario for scenario in corpus.MOVIE_TRACK_SCENARIOS)
       for case in ("movie-tracks", "archived-movie-tracks")},
    **{f"{prefix}keyed-movie-{flags}": ("media-keyed-calibration",) for prefix in ("", "archived-") for flags in range(7)},
    **{f"{prefix}vector-{kind}": tuple("media-vectors-" + scenario for scenario in corpus.MEDIA_VECTOR_SCENARIOS)
       for prefix in ("", "archived-") for kind in ("images", "movie")},
    **{f"{prefix}keyed-vector-{kind}-{flags}": ("media-vectors-keyed-calibration",)
       for prefix in ("", "archived-") for kind in ("images", "movie") for flags in range(7)},
}

# Edits that start from the saved project of another edit, so that a reopened project is edited too.
CONTINUED_EDITS = {"first-mark": "empty-marks", "first-vector": "empty-vectors"}

# Key frames of the point masses after an edit, where the case does not give them (MoTrack's and Tracker's rule: a new or
# moved mark is a key frame).
EDITED_KEY_FRAMES = {
    "marks": [[0, 3], [7]], "empty-marks": [[], [0]], "first-mark": [[4], [0]],
    "create-mass": [[0], [0], [1, 4, 8]], "create-empty-mass": [[0], [0], []],
    "delete-mass": [[0]], "delete-selected-mass": [[0]], "delete-all-masses": [],
    "media": [[0, 1, 2]], "media-clip": [[0, 1, 2]], "media-clip-single": [[0, 1, 2]], "media-calibration": [[0, 1, 2]],
    "archive-group": [[0, 1, 2]], "archive-group-reverse": [[0, 1, 2]],
    "delete-plot-owner": [[0, 2], [1, 3]], "delete-plot-guest": [[0, 2], [1, 3]], "delete-first-plot-guest": [[0, 2], [0, 2]],
    "delete-first-table-owner": [[0, 2], [1, 3]], "delete-selected-table-owner": [[0, 2], [1, 3]],
    "delete-last-table-owner": [[0, 2], [0, 2]], "delete-all-table-owners": [],
}


def baseline(case):
    return json.loads(corpus.expected_path(case).read_text(encoding="utf-8"))["project"]


# Cases with a movie whose frames the manifest does not list: Tracker cannot open the first one's archive.
MOVIE_CASES = {"archived-avi", "ball-toss"}


def edited_expectation(case, edit):
    """What an edit must give, stated independently of MoTrack: the project's values, and the case with its other
    expectations (tracks, selection, calibration, references) as the edit changes them. A fixed origin or angle has one
    value, the last key's; MoTrack keeps what the user entered in each key, and Tracker would change the other keys."""
    original = baseline(case)
    if edit == UNEDITED:
        return original, case
    if edit == "mass":
        return corpus.mass_roundtrip_expected(case), case
    if edit in {"marks", "empty-marks", "first-mark"}:
        # corpus.py states "first-mark" for Tracker's own file; here the project comes from the original one.
        return {**corpus.mark_roundtrip_expected(case, edit), "source_version": original["source_version"]}, case
    if edit in {"vectors", "empty-vectors", "first-vector"}:
        expected = corpus.vector_roundtrip_expected(case, edit)
        return {**expected, **{key: original[key] for key in ("length_unit", "mass_unit", "time_unit")}}, case
    if edit in {"snap-origin", "snap-vector"}:
        # Tracker would move these tails to the origin and to vector A's tip. MoTrack keeps what the user marked.
        sample = original["vectors"][0 if edit == "snap-origin" else 1]["samples"][0]
        sample["tail"] = [321.0, 240.0] if edit == "snap-origin" else [14.0, 16.0]
        return original, case
    if edit in {"clip", "clip-boundary"}:
        return {**corpus.clip_roundtrip_expected(case, edit == "clip-boundary"), "vectors": original["vectors"]}, case
    if edit in {"clip-timing", "clip-timing-range"}:
        timing = corpus.clip_timing_expected(edit == "clip-timing-range")
        return (corpus.clip_timing_roundtrip_expected(case, edit == "clip-timing-range"),
                {**case, "session_time_samples": timing["time_samples"], "session_frame_duration_ms": timing["frame_duration_ms"]})
    if edit == "keyed-calibration":
        return (corpus.keyed_calibration_roundtrip_expected(case),
                {**case, "session_calibration": corpus.keyed_calibration_expected(True)})
    if edit == "mixed-calibration":
        return (corpus.mixed_calibration_roundtrip_expected(case),
                {**case, "session_calibration": corpus.mixed_calibration_expected(case, True, normalized=False)})
    simple = {"mass-unit": corpus.mass_unit_roundtrip_expected, "time-unit": corpus.time_unit_roundtrip_expected,
              "length-unit": corpus.length_unit_roundtrip_expected, "calibration": corpus.calibration_roundtrip_expected,
              "media": corpus.linked_media_roundtrip_expected}
    if edit in simple:
        return simple[edit](case), case
    if edit in corpus.RENAME_MODES:
        return corpus.rename_roundtrip_expected(case, edit)
    if edit.startswith("create-"):
        create = corpus.create_mass_roundtrip_expected if edit.endswith("-mass") else corpus.create_vector_roundtrip_expected
        return create(case, edit.startswith("create-empty-"))
    if edit.startswith("delete-"):
        return corpus.deletion_roundtrip_expected(case, edit)
    if edit in {"media-clip", "media-clip-single"}:
        return corpus.linked_media_clip_expected(case, edit == "media-clip-single")
    if edit == "media-calibration":
        return corpus.linked_movie_calibration_expected(case)
    if edit == "media-keyed-calibration":
        expected, edited = corpus.keyed_movie_roundtrip_expected(case)
        return expected, {**edited, "session_calibration": corpus.keyed_movie_calibration(case, True, normalized=False)}
    if edit == "media-vectors-keyed-calibration":
        expected, edited = corpus.media_vector_roundtrip_expected(case, "keyed-calibration")
        return expected, {**edited, "session_calibration": corpus.keyed_vector_calibration(case, True, normalized=False)}
    for prefix, expectation in (("movie-tracks-", corpus.movie_tracks_roundtrip_expected),
                                ("media-vectors-", corpus.media_vector_roundtrip_expected)):
        if edit.startswith(prefix):
            return expectation(case, edit.removeprefix(prefix))
    raise ValueError(f"{case['id']}: no expected values for the edit {edit}")


def expected_references(case):
    """The references between tracks that a case must have: (owner, kind, slot, target)."""
    result = []
    for center in case.get("session_centers", []):
        result += [(center["name"], "member-of", slot, name) for slot, name in enumerate(center["members"])]
    for total in case.get("session_sums", []):
        result += [(total["name"], "member-of", slot, name) for slot, name in enumerate(total["members"])]
    for tool in case.get("session_attachments", []):
        result += [(tool["name"], "attached-to", slot, name) for slot, name in enumerate(tool["targets"]) if name is not None]
    for model in case.get("session_models", []):
        result += [(model["name"], "member-of", slot, name) for slot, name in enumerate(model["particles"])]
        if model["booster"] is not None:
            result.append((model["name"], "booster-of", 0, model["booster"]))
    return sorted(result)


def check_document(document, case, edit, tolerance, label):
    """Compare one reopened experiment with the values that its case and edit must give."""
    expected, edited = edited_expectation(case, edit)
    corpus.compare(expected, document["project"], tolerance, label + ".project")
    corpus.compare("known", document["associations"], tolerance, label + ".associations")
    if "session_tracks" in edited:
        corpus.compare(edited["session_tracks"], document["tracks"], tolerance, label + ".tracks")
        references = sorted((item["owner"], item["kind"], item["slot"], item["target"]) for item in document["references"])
        if references != expected_references(edited):
            raise ValueError(f"{label}.references: expected {expected_references(edited)}, got {references}")
    if "session_selected_track" in edited or "session_names" in edited:
        selected = (edited["session_selected_track"] if "session_selected_track" in edited
                    else edited["session_names"]["selected_track"])
        corpus.compare(selected, document["selected_track"], tolerance, label + ".selected_track")
    if "session_calibration" in edited:
        corpus.compare(edited["session_calibration"], document["calibration"], tolerance, label + ".calibration")
    keys = EDITED_KEY_FRAMES.get(edit, edited.get("session_key_frames"))
    if keys is not None:
        corpus.compare(keys, document["key_frames"], tolerance, label + ".key_frames")
    if "session_media" not in case:
        corpus.compare(case["id"] in MOVIE_CASES, document["movie"], tolerance, label + ".movie")
    else:
        movie = case["session_media"]["class"] == "org.opensourcephysics.media.xuggle.XuggleVideo"
        corpus.compare(movie, document["movie"], tolerance, label + ".movie")
        times = [frame["time_ms"] / 1000.0 for frame in case["session_media"]["frames"]] if movie else []
        corpus.compare(times, document["movie_frame_times"], tolerance, label + ".movie_frame_times")
    if not document["movie"]:  # The frame times of a movie time it.
        if "session_frame_duration_ms" in edited:
            corpus.compare(edited["session_frame_duration_ms"], document["frame_duration_ms"], tolerance, label + ".frame_duration_ms")
        if "session_time_samples" in edited:
            steps = document["state"]["clip"]["steps"]
            samples = [{"frame": step[1], "time_ms": step[2]} for step in (steps[0], steps[-1])]
            corpus.compare(edited["session_time_samples"], samples, tolerance, label + ".time_samples")
    if "assets" in case:
        media = sorted(asset["sha256"] for asset in case["assets"])
        if sorted(item or "missing" for item in document["media_sha256"]) != media:
            raise ValueError(f"{label}.media: the project does not find its media files with their original contents")


def archive_members(case, cache, by_id):
    """Each experiment of a case in the order of its file, as (archive member or None, its own corpus case or None)."""
    if "session_archive_tabs" in case:
        return [(tab["member"], by_id[tab["case"]]) for tab in case["session_archive_tabs"]]
    if "project_member" not in case:
        return [(None, case)]
    with zipfile.ZipFile(source_path(case, cache)) as archive:
        members = [entry.filename for entry in archive.infolist() if entry.filename.lower().endswith(".trk")]
    return [(member, case if member == case["project_member"] else None) for member in members]


def source_path(case, cache):
    return corpus.local_fixture_path(case) if "local_file" in case else cache / "fixtures" / case["file"]


def prepare_input(case, cache, edit, folder):
    """A copy of the case's file with the media that it links, at the same places."""
    source = source_path(case, cache)
    folder.mkdir(parents=True)
    if edit in corpus.RENAME_MODES:
        return corpus.rename_source(corpus.project_path(case, cache), folder, edit)
    target = folder / source.name
    shutil.copyfile(source, target)
    if "project_member" not in case:
        for asset in case.get("assets", []):
            original = corpus.local_fixture_path(asset)
            copied = folder / original.relative_to(source.parent)
            copied.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(original, copied)
    return target


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def member_digests(path, members):
    """The digest of every experiment's original XML, and of the archive that holds it."""
    if members[0][0] is None:
        return [sha256(path)], None
    with zipfile.ZipFile(path) as archive:
        return [hashlib.sha256(archive.read(member)).hexdigest() for member, _ in members], sha256(path)


def save_edit(probe, version, case, edit, source, saved):
    saved.mkdir(parents=True)
    report = saved / "saved.json"
    try:
        corpus.run([probe, "--native-save", version, edit, str(source), str(saved), str(report)])
    except ValueError as error:
        raise ValueError(f"{case['id']}/{edit}: {error}") from error
    return json.loads(report.read_text(encoding="utf-8"))["documents"]


def check_native_case(probe, version, case, cache, by_id, root, tolerance):
    """Save one case after each of its edits, move everything to another folder without the original file, and compare
    what another process then opens. Returns the number of projects."""
    members = archive_members(case, cache, by_id)
    edits = (UNEDITED, *NATIVE_EDITS.get(case["id"], ()))
    expected, projects = {}, {}
    work = root / "before"
    for phase in (0, 1):
        current = [edit for edit in edits if (edit in CONTINUED_EDITS) == bool(phase)]
        if not current:
            continue
        for edit in current:
            folder = work / edit
            if phase:
                source = projects[CONTINUED_EDITS[edit]] / "project.motrack"
                digests, archive = expected[CONTINUED_EDITS[edit]][1:]
            else:
                source = prepare_input(case, cache, edit, folder / "Aufgabe é")
                digests, archive = member_digests(source, members)
            expected[edit] = save_edit(probe, version, case, edit, source, folder / "saved"), digests, archive
            if not phase:
                source.unlink()  # The saved project must not need the original file.
        moved = root / f"moved é {phase}"
        work.rename(moved)
        projects |= {edit: moved / edit / "saved" for edit in current}
        files = [(edit, projects[edit] / "project.motrack", expected[edit][0]) for edit in current]
        files += [(edit, projects[edit] / "member.motrack", expected[edit][0][:1]) for edit in current if members[0][0] is not None]
        report = moved / "opened.json"
        corpus.run([probe, "--native-open", version, str(report), *(str(path) for _, path, _ in files)], timeout=120)
        opened = json.loads(report.read_text(encoding="utf-8"))["files"]
        if len(opened) != len(files):
            raise ValueError(f"{case['id']}: the probe did not open every saved project")
        for (edit, path, saved), result in zip(files, opened):
            label = f"{case['id']}/{edit}/{path.name}"
            # Exact, digit by digit: saving and opening again changes nothing.
            if difference := corpus.first_json_difference(saved, result["documents"]):
                raise ValueError(f"{label}: the reopened project differs from the saved one at {difference}")
            check_members(result["documents"], members, edit, expected[edit][1], expected[edit][2],
                          alone=path.name == "member.motrack", tolerance=tolerance, label=label)
    return len(edits)


def check_members(documents, members, edit, digests, archive, *, alone, tolerance, label):
    entries = list(zip(members, digests, strict=True))
    if edit == "archive-group-reverse":
        entries.reverse()
    if alone:
        entries = entries[:1]
    if len(documents) != len(entries):
        raise ValueError(f"{label}: {len(documents)} experiments instead of {len(entries)}")
    for document, ((member, case), digest) in zip(documents, entries):
        where = label if member is None else f"{label}!{member}"
        if document["member"] != member:
            raise ValueError(f"{where}: the project holds {document['member']} here")
        if document["source_sha256"] != digest or document["archive_sha256"] != archive:
            raise ValueError(f"{where}: the project does not keep the original Tracker data byte for byte")
        if case is None:
            continue
        # Only an edit of the whole archive changes its other experiments.
        first = member == members[0][0]
        if first or not edit.startswith("archive-group"):
            own = ("media" if edit.startswith("archive-group") else edit) if first else UNEDITED
            check_document(document, case, own, tolerance, where)
        else:
            expected = corpus.secondary_archive_roundtrip_expected(case)
            corpus.compare(expected, document["project"], tolerance, where + ".project")
            corpus.compare(EDITED_KEY_FRAMES[edit], document["key_frames"], tolerance, where + ".key_frames")


def require_every_edit(probe, manifest, root):
    """Fail if the probe knows an edit that no case has, if a case has one that the probe does not know, or if the table
    names a case that is not in the manifest."""
    report = root / "edits.json"
    corpus.run([probe, "--native-edits", str(report)])
    known = json.loads(report.read_text(encoding="utf-8"))["edits"]
    used = {edit for edits in NATIVE_EDITS.values() for edit in edits}
    cases = {case["id"] for case in manifest["cases"]}
    problems = [f"no case has the edit {edit}" for edit in sorted(set(known) - used)]
    problems += [f"the probe does not know the edit {edit}" for edit in sorted(used - set(known))]
    problems += [f"the corpus does not have the case {case}" for case in sorted(NATIVE_EDITS.keys() - cases)]
    if problems:
        raise ValueError("native-check: " + "; ".join(problems))


def check_native(manifest, cache, probe, scratch=corpus.ROOT / "build"):
    """Every corpus case and every edit, saved as `.motrack` and opened again, on any platform and without Java."""
    for path, artifact in corpus.artifacts(manifest, cache):
        if artifact is not manifest["reference"] and artifact not in manifest["reference"].get("runtime_dependencies", []):
            corpus.verify_file(path, artifact)
    probe = str(Path(probe).resolve())
    by_id = {case["id"]: case for case in manifest["cases"]}
    scratch.mkdir(parents=True, exist_ok=True)
    failures = []
    with tempfile.TemporaryDirectory(prefix="native-check-", dir=scratch) as temporary:
        root = Path(temporary)
        require_every_edit(probe, manifest, root)
        for version in NATIVE_FORMATS:
            projects = 0
            for case in manifest["cases"]:
                folder = root / f"{version}-{case['id']}"
                try:
                    projects += check_native_case(probe, version, case, cache, by_id, folder, manifest["tolerance"])
                except (ValueError, OSError, KeyError) as error:
                    failures.append(str(error) if isinstance(error, ValueError) else f"{case['id']}: {error!r}")
                shutil.rmtree(folder, ignore_errors=True)
            print(f"native-check: format {version}: {len(manifest['cases'])} cases, {projects} projects saved and opened again "
                  f"with the same and the expected values ({projects - len(manifest['cases'])} of them edited)"
                  if not failures else f"native-check: format {version}: {len(failures)} cases failed")
    if failures:
        raise ValueError("\n".join(failures))


# What Tracker itself wrote in the last `session` run: its saved copy of every case, and of two tabsets.
TRACKER_OUTPUT = "tracker-output"
TABSET_CASES = ("linked-images", "multitab-images", "secondary-images")


def resaved_cases(manifest):
    """Each file that `session` lets Tracker save, by name, with the case whose values it must have."""
    by_id = {case["id"]: case for case in manifest["cases"]}
    result = {}
    for case in manifest["cases"]:
        if not case.get("session_tracks"):
            continue
        tabs = case.get("session_archive_tabs")
        if tabs:
            result |= {f"{case['id']}-{index}.trk": by_id[tab["case"]] for index, tab in enumerate(tabs)}
        else:
            result[f"{case['id']}.trk"] = case
    return result


def original_selected_track(case, cache):
    """The track that the original file selects. The manifest names it, or it is read from the file without MoTrack."""
    if "session_selected_track" in case:
        return case["session_selected_track"]
    if "session_names" in case:
        return case["session_names"]["selected_track"]
    with corpus.minidom.parse(str(source_path(case, cache))) as document:
        names = ["".join(part.data for part in node.childNodes) for node in document.documentElement.childNodes
                 if node.nodeName == "property" and node.getAttribute("name") == "selectedtrack"]
    return names[-1] if names else None


def has_tabsets(manifest):
    """Reduced manifests in tests may leave out the cases of the tabsets."""
    return set(TABSET_CASES) <= {case["id"] for case in manifest["cases"]}


class TrackerOutput:
    """Collects what Tracker writes during a `session` run and puts it in the cache when the whole run has passed, so that
    `resave-check` can read it later, with a MoTrack that is built by then."""

    def __init__(self, manifest, cache, folder):
        self.manifest, self.target, self.folder = manifest, cache / "reports" / TRACKER_OUTPUT, folder
        folder.mkdir()

    def add(self, name, file):
        shutil.copyfile(file, self.folder / name)

    def publish(self):
        if self.target.exists():
            shutil.rmtree(self.target)
        names = sorted(path.relative_to(self.folder).as_posix() for path in self.folder.rglob("*") if path.is_file())
        index = {"reference_version": self.manifest["reference"]["version"], "manifest_sha256": manifest_digest(self.manifest),
                 "files": {name: sha256(self.folder / name) for name in names}}
        (self.folder / "index.json").write_text(json.dumps(index, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        self.folder.rename(self.target)


def manifest_digest(manifest):
    return hashlib.sha256(json.dumps(manifest, sort_keys=True).encode("utf-8")).hexdigest()


def tabset_files(folder):
    lesson = folder / "tabset" / "lesson é"
    return [lesson / name for name in ("linked-images.trk", "multitab-images.trz", "secondary-images.trk")]


def save_tracker_tabsets(manifest, cache, java, classes, folder, display):
    """Tracker opens two tabsets that this checker writes and saves both again. The second one lists a member of an archive."""
    by_id = {case["id"]: case for case in manifest["cases"]}
    cases = [by_id[name] for name in TABSET_CASES]
    files = tabset_files(folder)
    shutil.copytree(corpus.local_fixture_path(cases[0]).parent, files[0].parent)
    for path, case in zip(files, cases, strict=True):
        corpus.verify_file(path, case)
    linked, archive, secondary = files
    sets = folder / "tabset" / "sets"
    sets.mkdir()
    entry = lambda path, member="": (path.as_posix() + member, f"../{path.parent.name}/{path.name}{member}")
    tabs = {linked: (False, [(linked.name, [linked], cases[0])]), secondary: (False, [(secondary.name, [secondary], cases[2])]),
            archive: (True, [(tab["member"].removesuffix(".trk"), [archive], by_id[tab["case"]]) for tab in cases[1]["session_archive_tabs"]])}
    for name, entries, groups in [
            ("files", [entry(linked), entry(archive)], [tabs[linked], tabs[archive]]),
            ("member", [entry(archive, "!/second.trk"), entry(linked), entry(secondary)],
             [(False, [("second", [archive], cases[2])]), tabs[linked], tabs[secondary]])]:
        tabset = sets / f"{name}.trk"
        tabset.write_text(corpus.tracker_tabset_xml(entries), encoding="utf-8", newline="\n")
        session = folder / "tabset" / f"tracker-{name}"
        corpus.tracker_tabset_session(manifest, cache, java, classes, tabset, session, display, groups)
        shutil.rmtree(session.with_name(session.name + "-home"))
    print("tabset: passed (Tracker opened two tabsets, one with an archive member, and saved them)")


def check_tracker_tabsets(manifest, probe, folder, reports):
    """MoTrack reads the tabsets that Tracker saved. The folder has moved since, so only relative paths resolve."""
    linked, archive, secondary = (path.resolve() for path in tabset_files(folder))
    by_id = {case["id"]: case for case in manifest["cases"]}
    tabs = [by_id[tab["case"]] for tab in by_id["multitab-images"]["session_archive_tabs"]]
    members = [tab["member"] for tab in by_id["multitab-images"]["session_archive_tabs"]]
    single = {linked: [by_id["linked-images"]], secondary: [by_id["secondary-images"]], archive: tabs}
    # Tracker saves a member's tab as its whole archive, and lists an archive once for each of its tabs.
    for name, expected in [("sets/files", [(linked, ""), (archive, "")]), ("tracker-files/tracker-tabset", [(linked, ""), (archive, "")]),
                           ("sets/member", [(archive, "second.trk"), (linked, ""), (secondary, "")]),
                           ("tracker-member/tracker-tabset", [(archive, ""), (linked, ""), (secondary, "")])]:
        tabset = folder / "tabset" / f"{name}.trk"
        items, _ = corpus.motrack_tabset_files(probe, tabset, reports / "tabset.json")
        if corpus.resolved_targets(items) != expected:
            raise ValueError(f"tabset {name}: MoTrack resolves {corpus.resolved_targets(items)} instead of {expected}")
        # Opened as the application does. An entry for one member opens its whole archive, with the other tabs hidden
        # (docs/workspace-sessions.md), so every experiment of each file is there.
        output = reports / "opened.json"
        corpus.run([probe, "--open", str(tabset), str(output)])
        opened = json.loads(output.read_text(encoding="utf-8"))
        wanted = [(member, len(baseline(case)["point_masses"])) for path, _ in expected
                  for member, case in zip(members if path == archive else [None], single[path], strict=True)]
        found = [(item["member"], item["point_masses"]) for item in opened["experiments"]]
        if opened.get("tabset_problems") != [] or found != wanted:
            raise ValueError(f"tabset {name}: MoTrack does not open every experiment: {opened}")


def check_resaves(manifest, cache, probe):
    """MoTrack reads every file that Tracker saved in the last `session` run, with the values of the original case."""
    folder = cache / "reports" / TRACKER_OUTPUT
    index = folder / "index.json"
    if not index.is_file():
        raise ValueError("resave-check: there is no output of Tracker; run corpus.py session first")
    recorded = json.loads(index.read_text(encoding="utf-8"))
    if (recorded["reference_version"], recorded["manifest_sha256"]) != (manifest["reference"]["version"], manifest_digest(manifest)):
        raise ValueError("resave-check: the output of Tracker is from another corpus; run corpus.py session again")
    for name, digest in recorded["files"].items():
        if not (folder / name).is_file() or sha256(folder / name) != digest:
            raise ValueError(f"resave-check: {name} is not the file that Tracker saved; run corpus.py session again")
    cases = resaved_cases(manifest)
    missing = sorted(set(cases) - recorded["files"].keys())
    if missing or not cases:
        raise ValueError(f"resave-check: Tracker's copies are missing: {', '.join(missing) or 'all'}")
    probe = str(Path(probe).resolve())
    tolerance = manifest["tolerance"]
    filled = 0
    with tempfile.TemporaryDirectory(prefix="resave-check-", dir=cache) as temporary:
        reports = Path(temporary)
        for name, case in cases.items():
            output = reports / "read.json"
            corpus.run([probe, "--import", str(folder / name), str(output)])
            document = json.loads(output.read_text(encoding="utf-8"))
            expected = baseline(case)
            # Tracker writes its own version and the units that it uses when a file has none.
            expected["source_version"] = manifest["reference"]["version"]
            expected.update(corpus.session_units(case, expected))
            corpus.compare(expected, document["project"], tolerance, name)
            corpus.compare(original_selected_track(case, cache), document["selected_track"], tolerance, name + ".selected_track")
            # The original files name no key frames, so every mark is one, and Tracker writes them all. MoTrack must have
            # read the list itself: without it, it would take every mark too.
            keys = [[sample["frame"] for sample in mass["samples"]] for mass in expected["point_masses"]]
            corpus.compare(case.get("session_key_frames", keys), keys, tolerance, name + ".expected_key_frames")
            corpus.compare(keys, document["saved_key_frames"], tolerance, name + ".saved_key_frames")
            corpus.compare(keys, document["key_frames"], tolerance, name + ".key_frames")
            filled += sum(bool(frames) for frames in keys)
        if not filled:
            raise ValueError("resave-check: no file of Tracker has key frames to compare")
        tabsets = has_tabsets(manifest)
        if tabsets:
            check_tracker_tabsets(manifest, probe, folder, reports)
    print(f"resave-check: MoTrack reads the original values from all {len(cases)} files that Tracker saved, with the key frames of {filled} point masses"
          + (", and every experiment of its tabsets" if tabsets else ""))
