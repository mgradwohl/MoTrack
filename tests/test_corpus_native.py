"""Failure-path tests for native-check and resave-check, without the probe and without Java."""

import copy
from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import corpus
import corpus_native as native

TOLERANCE = {"absolute": 1e-9, "relative": 1e-9}

# The edits that the removed round trip with Tracker exported (#473), written out: cases, then the edits of each of them.
PINNED_EDITS = [
    ("protractor",
     "clip-timing clip-timing-range create-empty-mass create-mass delete-all-masses delete-mass delete-selected-mass "
     "empty-marks first-mark marks mass mass-unit name time-unit unselected-name"),
    ("independent-vectors",
     "calibration clip clip-boundary create-empty-vector create-vector delete-all-vectors delete-vector empty-vectors "
     "first-vector length-unit snap-origin snap-vector vector-name vectors"),
    ("empty-units",
     "mass"),
    ("keyed-calibration",
     "keyed-calibration"),
    ("mixed-calibration-1 mixed-calibration-2 mixed-calibration-3 mixed-calibration-4 mixed-calibration-5 "
     "mixed-calibration-6",
     "mixed-calibration"),
    ("table-default-format-owners",
     "delete-all-table-owners delete-first-table-owner delete-last-table-owner delete-selected-table-owner"),
    ("plot-guests",
     "delete-first-plot-guest delete-plot-guest delete-plot-owner plot-guest-name plot-owner-name"),
    ("center-of-mass",
     "center-member-name"),
    ("attachments",
     "attachment-first-name attachment-last-name"),
    ("model-dependencies",
     "model-booster-name"),
    ("linked-images",
     "media media-clip media-clip-single"),
    ("archived-images",
     "media media-clip"),
    ("multitab-images",
     "archive-group archive-group-reverse media"),
    ("linked-movie linked-mov",
     "media media-calibration media-clip media-clip-single"),
    ("archived-movie",
     "archive-group archive-group-reverse media media-calibration media-clip media-clip-single"),
    ("movie-tracks archived-movie-tracks",
     "movie-tracks-create movie-tracks-delete-all movie-tracks-delete-selected movie-tracks-delete-unselected "
     "movie-tracks-replace movie-tracks-selected-name movie-tracks-unselected-name"),
    ("keyed-movie-0 keyed-movie-1 keyed-movie-2 keyed-movie-3 keyed-movie-4 keyed-movie-5 keyed-movie-6 "
     "archived-keyed-movie-0 archived-keyed-movie-1 archived-keyed-movie-2 archived-keyed-movie-3 "
     "archived-keyed-movie-4 archived-keyed-movie-5 archived-keyed-movie-6",
     "media-keyed-calibration"),
    ("vector-images vector-movie archived-vector-images archived-vector-movie",
     "media-vectors-authoring media-vectors-delete-all media-vectors-empty media-vectors-geometry "
     "media-vectors-replace media-vectors-samples"),
    ("keyed-vector-images-0 keyed-vector-images-1 keyed-vector-images-2 keyed-vector-images-3 keyed-vector-images-4 "
     "keyed-vector-images-5 keyed-vector-images-6 keyed-vector-movie-0 keyed-vector-movie-1 keyed-vector-movie-2 "
     "keyed-vector-movie-3 keyed-vector-movie-4 keyed-vector-movie-5 keyed-vector-movie-6 "
     "archived-keyed-vector-images-0 archived-keyed-vector-images-1 archived-keyed-vector-images-2 "
     "archived-keyed-vector-images-3 archived-keyed-vector-images-4 archived-keyed-vector-images-5 "
     "archived-keyed-vector-images-6 archived-keyed-vector-movie-0 archived-keyed-vector-movie-1 "
     "archived-keyed-vector-movie-2 archived-keyed-vector-movie-3 archived-keyed-vector-movie-4 "
     "archived-keyed-vector-movie-5 archived-keyed-vector-movie-6",
     "media-vectors-keyed-calibration"),
]


class NativeCheckTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.manifest = corpus.load_manifest()
        self.by_id = {case["id"]: case for case in self.manifest["cases"]}

    def test_the_table_of_edits_cannot_lose_one_unnoticed(self):
        # A new edit or case is added here too.
        pinned = {case: sorted(edits.split()) for cases, edits in PINNED_EDITS for case in cases.split()}
        self.assertEqual({case: sorted(edits) for case, edits in native.NATIVE_EDITS.items()}, pinned)
        self.assertEqual(sum(map(len, pinned.values())), 152)

    def test_every_edit_has_expected_values_that_differ_from_the_original(self):
        # A snapped vector's raw value and a renamed center are in the project's values too; nothing may stay as it was.
        for name, edits in native.NATIVE_EDITS.items():
            case = self.by_id[name]
            for edit in edits:
                with self.subTest(case=name, edit=edit):
                    if edit.startswith("archive-group"):
                        edit = "media"
                    expected, edited = native.edited_expectation(case, edit)
                    self.assertTrue(expected != native.baseline(case) or edited != case)
        with self.assertRaisesRegex(ValueError, "no expected values"):
            native.edited_expectation(self.by_id["protractor"], "unknown")

    def test_a_missing_edit_or_case_fails(self):
        known = sorted({edit for edits in native.NATIVE_EDITS.values() for edit in edits})

        def check(edits, manifest=self.manifest):
            def run(command, **_):
                Path(command[-1]).write_text(json.dumps({"edits": edits}), encoding="utf-8")
            with patch.object(corpus, "run", side_effect=run):
                native.require_every_edit("probe", manifest, self.root)

        check(known)
        with self.assertRaisesRegex(ValueError, "no case has the edit future"):
            check([*known, "future"])
        with self.assertRaisesRegex(ValueError, "the probe does not know the edit mass$"):
            check([edit for edit in known if edit != "mass"])
        with self.assertRaisesRegex(ValueError, "the corpus does not have the case protractor"):
            check(known, {"cases": [case for case in self.manifest["cases"] if case["id"] != "protractor"]})

    def document(self, name):
        """A report as the probe writes it, with exactly the values that an unedited case must have."""
        case = self.by_id[name]
        names = case.get("session_names", {"selected_track": None})
        return case, {
            "member": None, "project": native.baseline(case), "associations": "known", "tracks": case["session_tracks"],
            "references": [dict(zip(("owner", "kind", "slot", "target"), item)) for item in native.expected_references(case)],
            "selected_track": case.get("session_selected_track", names["selected_track"]),
            "calibration": case.get("session_calibration"), "key_frames": case.get("session_key_frames"), "movie": False,
            "movie_frame_times": [], "frame_duration_ms": None, "media_sha256": [asset["sha256"] for asset in case.get("assets", [])],
            "source_sha256": "source", "archive_sha256": None}

    def test_each_wrong_value_is_found(self):
        case, good = self.document("center-of-mass")
        check = lambda document: native.check_document(document, case, native.UNEDITED, self.manifest["tolerance"], "case")
        check(good)
        self.assertTrue(good["references"])

        def changed(change):
            document = copy.deepcopy(good)
            change(document)
            with self.assertRaises(ValueError) as raised:
                check(document)
            return str(raised.exception)

        self.assertIn("case.project", changed(lambda document: document["project"]["point_masses"][0].update(mass=99.0)))
        self.assertIn("case.references", changed(lambda document: document["references"].pop()))
        self.assertIn("case.tracks", changed(lambda document: document["tracks"].reverse()))
        self.assertIn("case.associations", changed(lambda document: document.update(associations="unknown")))
        self.assertIn("case.movie", changed(lambda document: document.update(movie=True)))

    def test_a_lost_media_file_or_original_is_found(self):
        members = [(None, None)]
        document = {"member": None, "source_sha256": "a", "archive_sha256": None}
        check = lambda documents, digests=("a",): native.check_members(
            documents, members, native.UNEDITED, list(digests), None, alone=False, tolerance=None, label="case")
        check([document])
        with self.assertRaisesRegex(ValueError, "original Tracker data byte for byte"):
            check([document], ["b"])
        with self.assertRaisesRegex(ValueError, "2 experiments instead of 1"):
            check([document, document])
        case, good = self.document("linked-images")
        good["media_sha256"][1] = None
        good["state"] = {"clip": {"steps": []}}
        case = {key: value for key, value in case.items()
                if key in {"id", "expected", "assets", "session_tracks"}}
        with self.assertRaisesRegex(ValueError, "does not find its media files"):
            native.check_document(good, case, native.UNEDITED, self.manifest["tolerance"], "case")

    def test_a_difference_after_reopening_fails_the_case(self):
        case = self.by_id["plot-guests"]
        saved = {"value": 1}

        def run(command, **_):
            if command[1] == "--native-save":
                Path(command[5], "project.motrack").write_text("saved", encoding="utf-8")
                Path(command[6]).write_text(json.dumps({"documents": [saved]}), encoding="utf-8")
            else:
                self.assertEqual(command[1], "--native-open")
                # The Tracker files are gone before the projects are opened.
                self.assertEqual(list(self.root.rglob("*.trk")), [])
                files = [{"documents": [{"value": 1 if index else 2}]} for index in range(len(command) - 4)]
                Path(command[3]).write_text(json.dumps({"files": files}), encoding="utf-8")

        with patch.object(corpus, "run", side_effect=run), \
                self.assertRaisesRegex(ValueError, r"plot-guests/unedited/project.motrack: .* differs from the saved one at \$\[0\].value"):
            native.check_native_case("probe", "7", case, self.root / "cache", self.by_id, self.root / "work", TOLERANCE)

    def test_the_check_reports_every_failing_case(self):
        manifest = {**self.manifest, "cases": [self.by_id["plot-guests"], self.by_id["protractor"]]}
        failure = lambda probe, version, case, *_: (_ for _ in ()).throw(ValueError(case["id"] + " failed"))
        with patch.object(corpus, "artifacts", return_value=[]), patch.object(native, "require_every_edit"), \
                patch.object(native, "check_native_case", side_effect=failure), redirect_stdout(io.StringIO()), \
                self.assertRaisesRegex(ValueError, "plot-guests failed\nprotractor failed"):
            native.check_native(manifest, self.root / "cache", "probe", self.root / "scratch")
        self.assertEqual(list((self.root / "scratch").iterdir()), [])

    def test_the_commands_need_a_probe_and_run_their_check(self):
        for command, target in [("native-check", "check_native"), ("resave-check", "check_resaves")]:
            with self.subTest(command=command), patch.object(corpus, "load_manifest", return_value=self.manifest):
                with patch.object(sys, "argv", ["corpus.py", command]), patch("sys.stderr", new_callable=io.StringIO), \
                        self.assertRaises(SystemExit):
                    corpus.main()
                with patch.object(sys, "argv", ["corpus.py", command, "--probe", "p"]), patch.object(native, target) as check:
                    corpus.main()
                check.assert_called_once()


class ResaveCheckTests(unittest.TestCase):
    """The files that `session` keeps for `resave-check`."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.cache = Path(directory.name).resolve()
        (self.cache / "reports").mkdir()
        manifest = corpus.load_manifest()
        self.manifest = {**manifest, "cases": [case for case in manifest["cases"] if case["id"] == "plot-guests"]}
        self.saved = self.cache / "reports" / native.TRACKER_OUTPUT / "plot-guests.trk"

    def publish(self, name="plot-guests.trk"):
        output = native.TrackerOutput(self.manifest, self.cache, self.cache / "kept")
        source = self.cache / "tracker-resaved.trk"
        source.write_text("saved by Tracker", encoding="utf-8")
        output.add(name, source)
        output.publish()

    def check(self, change=lambda document: None):
        def run(command, **_):
            project = native.baseline(self.manifest["cases"][0])
            project["source_version"] = self.manifest["reference"]["version"]
            project.update(corpus.session_units(self.manifest["cases"][0], project))
            self.assertEqual(command[1], "--import")
            # As the fixture's XML has them, and as Tracker writes them for its marks.
            document = {"project": project, "selected_track": "mass A", "saved_key_frames": [[0, 2], [0, 2], [1, 3]],
                        "key_frames": [[0, 2], [0, 2], [1, 3]]}
            change(document)
            Path(command[-1]).write_text(json.dumps(document), encoding="utf-8")
        with patch.object(corpus, "run", side_effect=run), redirect_stdout(io.StringIO()) as output:
            native.check_resaves(self.manifest, self.cache, "probe")
        return output.getvalue()

    def test_reads_what_the_last_session_kept(self):
        with self.assertRaisesRegex(ValueError, "run corpus.py session first"):
            self.check()
        self.publish()
        self.assertIn("all 1 files that Tracker saved", self.check())
        self.publish()  # A second session replaces the files of the first one.
        self.check()
        with self.assertRaisesRegex(ValueError, "plot-guests.trk.length_unit"):
            self.check(lambda document: document["project"].update(length_unit="wrong"))

    def test_finds_lost_key_frames_and_a_lost_selection(self):
        self.publish()
        self.assertIn("key frames of 3 point masses", self.check())
        for field, value in [("saved_key_frames", [[0], [0, 2], [1, 3]]),  # The last key is lost.
                             ("saved_key_frames", [[], [], []]),  # All are lost. Every mark then still is a key frame.
                             ("key_frames", [[0], [0, 2], [1, 3]]), ("selected_track", None), ("selected_track", "mass B")]:
            with self.subTest(field=field, value=value), self.assertRaisesRegex(ValueError, "plot-guests.trk." + field):
                self.check(lambda document: document.update({field: value}))

    def test_fails_if_no_key_frames_were_compared(self):
        manifest = corpus.load_manifest()
        self.manifest = {**manifest, "cases": [case for case in manifest["cases"] if case["id"] == "independent-vectors"]}
        self.publish("independent-vectors.trk")
        with self.assertRaisesRegex(ValueError, "no file of Tracker has key frames"):
            self.check(lambda document: document.update(selected_track=None, saved_key_frames=[], key_frames=[]))

    def test_refuses_missing_changed_and_old_files(self):
        self.publish()
        self.saved.write_text("another file", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "is not the file that Tracker saved"):
            self.check()
        self.publish()
        self.manifest["cases"][0] = {**self.manifest["cases"][0], "bytes": 1}
        with self.assertRaisesRegex(ValueError, "from another corpus"):
            self.check()
        self.publish("other.trk")
        with self.assertRaisesRegex(ValueError, "copies are missing: plot-guests.trk"):
            self.check()


if __name__ == "__main__":
    unittest.main()
