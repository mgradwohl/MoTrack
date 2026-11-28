"""Tests for the source-built upstream reference tools: tools/reference/build_upstream_reference.py and
run_upstream_reference.py (no network, no Java; only their selection, packaging and comparison logic)."""

import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools" / "reference"))
import build_upstream_reference as build
import run_upstream_reference as runner

SHA_A, SHA_B = "a" * 40, "b" * 40


class PinTests(unittest.TestCase):
    def test_committed_pins_are_full_revisions_and_hashed_jars(self):
        pins = build.load_pins()
        self.assertRegex(pins["tracker"]["revision"], r"^[0-9a-f]{40}$")
        self.assertRegex(pins["osp"]["revision"], r"^[0-9a-f]{40}$")
        self.assertIn("candidate", pins["status"])
        self.assertTrue(all(len(item["sha256"]) == 64 for item in pins["compile_dependencies"]))

    def test_xuggle_pin_is_the_corpus_manifest_dependency(self):
        manifest = json.loads((ROOT / "tests/corpus/manifest.json").read_text(encoding="utf-8"))
        pinned = {item["file"]: (item["bytes"], item["sha256"]) for item in manifest["reference"]["runtime_dependencies"]}
        ours = {item["file"]: (item["bytes"], item["sha256"]) for item in build.load_pins()["compile_dependencies"]}
        shared = pinned.keys() & ours.keys()
        self.assertTrue(shared)
        self.assertEqual({name: pinned[name] for name in shared}, {name: ours[name] for name in shared})

    def test_branch_names_and_short_revisions_are_refused(self):
        for value in ("SwingJS", "34b1b503", "A" * 40, SHA_A + "0", None):
            with self.assertRaises(ValueError):
                build.require_sha(value)
        self.assertEqual(build.require_sha(SHA_A), SHA_A)

    def test_invalid_dependency_pins_are_refused(self):
        pins = json.loads(build.PINS.read_text(encoding="utf-8"))
        for change in ({"file": "../evil.jar"}, {"path": "libraries/../x.jar"}, {"path": "https://example.invalid/x.jar"},
                       {"bytes": 0}, {"sha256": "abc"}):
            broken = json.loads(json.dumps(pins))
            broken["compile_dependencies"][0].update(change)
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "pins.json"
                path.write_text(json.dumps(broken), encoding="utf-8")
                with self.assertRaises(ValueError, msg=str(change)):
                    build.load_pins(path)


class SelectionTests(unittest.TestCase):
    def test_ant_patterns(self):
        self.assertTrue(build.ant_match("**/tracker/", "org/opensourcephysics/cabrillo/tracker/TFrame.class"))
        self.assertTrue(build.ant_match("**/ES6/", "ES6/tracker-capture.html"))
        self.assertTrue(build.ant_match("**/ejs/EjsRes.class", "org/opensourcephysics/ejs/EjsRes.class"))
        self.assertFalse(build.ant_match("**/ejs/EjsRes.class", "org/opensourcephysics/ejs/Other.class"))
        self.assertTrue(build.ant_match("**/frames/ImageFrame*", "org/opensourcephysics/frames/ImageFrame$1.class"))
        self.assertTrue(build.ant_match("**/*.zip", "a/b/assets.zip"))
        self.assertTrue(build.ant_match("**/*.zip", "assets.zip"))
        # A pattern without ** is anchored at the root, as upstream's `*.xml` and `test/` are.
        self.assertTrue(build.ant_match("*.xml", "EnterXYData.xml"))
        self.assertFalse(build.ant_match("*.xml", "org/x/default.xml"))
        self.assertTrue(build.ant_match("test/", "test/A.class"))
        self.assertFalse(build.ant_match("test/", "org/test/A.class"))
        self.assertFalse(build.ant_match("**/Tracker/", "org/tracker/A.class"))

    def test_jar_selection_follows_upstream_filesets(self):
        osp = build.TREES["osp"]["excludes"]
        tracker = build.TREES["tracker"]["excludes"]
        self.assertTrue(build.selected("org/opensourcephysics/display/OSPRuntime.class", osp))
        self.assertTrue(build.selected("org/opensourcephysics/resources/tools/tools.properties", osp))
        self.assertTrue(build.selected("javajs/async/Async.class", osp))
        self.assertFalse(build.selected("org/opensourcephysics/ejs/control/Thing.class", osp))
        self.assertFalse(build.selected("org/opensourcephysics/display3d/core/Element.class", osp))
        self.assertFalse(build.selected("davidson/tools/Thing.class", osp))
        self.assertFalse(build.selected("org/opensourcephysics/resources/tools/html/help.html", osp))
        self.assertFalse(build.selected("org/opensourcephysics/resources/osp-assets.zip", osp))
        self.assertFalse(build.selected("test/tools/Thing.class", tracker))
        self.assertFalse(build.selected("tracker.prefs", tracker))
        self.assertFalse(build.selected("org/opensourcephysics/cabrillo/tracker/.DS_Store", tracker))
        self.assertTrue(build.selected("org/opensourcephysics/cabrillo/tracker/Tracker.class", tracker))

    def test_first_folder_wins_and_cross_tree_conflicts_fail(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            trees = {"osp": base / "osp", "tracker": base / "tracker"}
            classes = {"osp": base / "classes-osp", "tracker": base / "classes-tracker"}
            files = {
                classes["osp"] / "org/opensourcephysics/tools/A.class": b"class",
                trees["osp"] / "src/org/opensourcephysics/tools/A.java": b"source",
                trees["osp"] / "src/org/opensourcephysics/resources/tools/t.properties": b"new",
                trees["osp"] / "resources/org/opensourcephysics/resources/tools/t.properties": b"old",
                trees["osp"] / "resources/org/opensourcephysics/resources/tools/same.gif": b"gif",
                trees["osp"] / "src/org/opensourcephysics/resources/tools/same.gif": b"gif",
                classes["tracker"] / "org/opensourcephysics/cabrillo/tracker/T.class": b"tracker",
                trees["tracker"] / "resources/ES6/page.html": b"html",
            }
            for folder in (*classes.values(), trees["tracker"] / "src"):
                folder.mkdir(parents=True)
            for path, data in files.items():
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
            entries, shadowed = build.staged_entries(trees, classes)
            self.assertEqual(sorted(entries), ["ES6/page.html", "org/opensourcephysics/cabrillo/tracker/T.class",
                                               "org/opensourcephysics/resources/tools/same.gif",
                                               "org/opensourcephysics/resources/tools/t.properties",
                                               "org/opensourcephysics/tools/A.class"])
            self.assertEqual(entries["org/opensourcephysics/resources/tools/t.properties"].read_bytes(), b"new")
            self.assertEqual(shadowed, ["osp/resources/org/opensourcephysics/resources/tools/t.properties"])
            clash = trees["tracker"] / "src/org/opensourcephysics/resources/tools/t.properties"
            clash.parent.mkdir(parents=True)
            clash.write_bytes(b"other")
            with self.assertRaisesRegex(ValueError, "Conflicting sources"):
                build.staged_entries(trees, classes)


class PackagingTests(unittest.TestCase):
    def test_manifest_wraps_at_72_bytes_and_parses(self):
        attributes = build.manifest_attributes(SHA_A, SHA_B, 1795060800, "17.0.1+1 (Vendor)")
        data = build.manifest_bytes(attributes)
        self.assertTrue(data.endswith(b"\r\n\r\n"))
        self.assertTrue(all(len(line) <= 72 for line in data.split(b"\r\n")))
        unfolded = dict(line.split(": ", 1) for line in data.decode("utf-8").replace("\r\n ", "").strip().split("\r\n"))
        self.assertEqual(unfolded, dict(attributes))
        self.assertEqual(unfolded["Main-Class"], "org.opensourcephysics.cabrillo.tracker.Tracker")
        # Tracker.checkIsJAR reads both attributes and expects the Xuggle "-server-" jar on the Class-Path.
        self.assertIn("-server-", unfolded["Class-Path"])
        self.assertEqual((unfolded["Tracker-Source-Revision"], unfolded["OSP-Source-Revision"]), (SHA_A, SHA_B))
        with self.assertRaises(ValueError):
            build.manifest_bytes([("Name", "two\nlines")])

    def test_build_date_is_utc_and_locale_independent(self):
        self.assertEqual(build.build_date(0), "Jan 01 1970")
        self.assertEqual(build.build_date(1795132799), "Nov 19 2026")
        self.assertEqual(build.build_date(1795132800), "Nov 20 2026")

    def test_jar_bytes_do_not_depend_on_time_order_or_location(self):
        manifest = build.manifest_bytes([("Manifest-Version", "1.0")])
        digests = []
        for order in (("b/B.class", "a/x/A.class", "a/r.gif"), ("a/r.gif", "b/B.class", "a/x/A.class")):
            with tempfile.TemporaryDirectory() as directory:
                base = Path(directory)
                entries = {}
                for index, name in enumerate(order):
                    source = base / f"{len(digests)}-{index}"
                    source.write_bytes(name.encode("utf-8") * 50)
                    entries[name] = source
                jar = base / "nested" / "out.jar"
                build.write_jar(jar, manifest, entries)
                digests.append(hashlib.sha256(jar.read_bytes()).hexdigest())
                with zipfile.ZipFile(jar) as archive:
                    names = archive.namelist()
                    self.assertEqual(names, ["META-INF/", "META-INF/MANIFEST.MF", "a/", "a/r.gif", "a/x/", "a/x/A.class", "b/",
                                             "b/B.class"])
                    self.assertEqual({info.date_time for info in archive.infolist()}, {build.ENTRY_TIME})
                    self.assertEqual({info.compress_type for info in archive.infolist()}, {zipfile.ZIP_STORED})
                    self.assertEqual(archive.read("META-INF/MANIFEST.MF"), manifest)
                self.assertEqual(build.file_digest(jar), (jar.stat().st_size, digests[-1]))
        self.assertEqual(digests[0], digests[1])

    def test_unexpected_entry_names_are_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "file"
            source.write_bytes(b"x")
            for name in ("../escape.class", "/absolute.class", "META-INF/MANIFEST.MF", "a/../b.class"):
                with self.assertRaises(ValueError, msg=name):
                    build.write_jar(Path(directory) / "out.jar", b"", {name: source})

    def test_dependency_verification_and_jar_differences(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            jar = base / "dependency.jar"
            jar.write_bytes(b"bytes")
            pin = {"file": "dependency.jar", "bytes": 5, "sha256": hashlib.sha256(b"bytes").hexdigest()}
            build.verify_dependency(jar, pin)
            for wrong in ({**pin, "bytes": 6}, {**pin, "sha256": "0" * 64}):
                with self.assertRaises(ValueError):
                    build.verify_dependency(jar, wrong)
            with self.assertRaises(ValueError):
                build.verify_dependency(base / "absent.jar", pin)
            for name, content in (("one.jar", {"same": b"1", "changed": b"2", "left": b"3"}),
                                  ("two.jar", {"same": b"1", "changed": b"x", "right": b"4"})):
                with zipfile.ZipFile(base / name, "w") as archive:
                    for entry, data in content.items():
                        archive.writestr(entry, data)
            self.assertEqual(build.jar_differences(base / "one.jar", base / "two.jar"), (["left"], ["right"], ["changed"]))


class RunnerTests(unittest.TestCase):
    TOLERANCE = {"absolute": 1e-10, "relative": 1e-12}

    def test_differences_lists_every_leaf_with_corpus_rules(self):
        expected = {"a": 1.0, "b": [1, 2, 3], "c": {"d": "x", "gone": True}, "n": 2, "s": "same"}
        actual = {"a": 1.0 + 1e-13, "b": [1, 5], "c": {"d": "y", "new": None}, "n": 2.0, "s": "same"}
        self.assertEqual(runner.differences(expected, actual, self.TOLERANCE, "case"), [
            "case.b: 3 items expected, 2 found",
            "case.b[1]: expected 2, got 5",
            'case.c.d: expected "x", got "y"',
            "case.c.gone: missing",
            "case.c.new: unexpected null",
            ])
        self.assertEqual(runner.differences(expected, expected, self.TOLERANCE), [])
        self.assertEqual(runner.differences({"a": 1.0}, {"a": 1.1}, self.TOLERANCE, "c"), ["c.a: expected 1.0, got 1.1"])
        self.assertEqual(runner.differences({"a": 1.0}, {"a": float("nan")}, self.TOLERANCE, "c"), ["c.a: expected 1.0, got nan"])
        self.assertEqual(len(runner.differences(list(range(100)), list(range(1, 101)), self.TOLERANCE, limit=7)), 7)

    def test_differences_agree_with_corpus_compare(self):
        sys.path.insert(0, str(ROOT / "tools"))
        import corpus
        for expected, actual in (({"a": [1.0, "x", 3]}, {"a": [1.0, "x", 3]}), ({"a": 1}, {"a": 1.0}), ({"a": 1.0}, {"a": 1}),
                                 ({"a": True}, {"a": 1}), ({"a": "x"}, {"a": None}), ({"a": [1]}, {"a": [1, 2]}),
                                 ({"a": 1.0}, {"a": "1.0"}), ({"a": 1}, {"b": 1})):
            try:
                corpus.compare(expected, actual, self.TOLERANCE)
                same = True
            except ValueError:
                same = False
            self.assertEqual(not runner.differences(expected, actual, self.TOLERANCE), same, msg=f"{expected} {actual}")

    def test_only_the_jar_version_label_is_read_as_the_pinned_one(self):
        report = {"reference_version": "6.3.5-261118", "project": {"source_version": "6.3.5-261118", "name": "x 6.3.5-261118"},
                  "list": ["6.3.5-261118", 6.3, None, {"version": "6.3.5-2611180"}], "6.3.5-261118": True}
        labels = runner.RelabelledJson("6.3.5-261118", "6.3.5")
        self.assertEqual(labels.loads(json.dumps(report)),
                         {"reference_version": "6.3.5", "project": {"source_version": "6.3.5", "name": "x 6.3.5-261118"},
                          "list": ["6.3.5", 6.3, None, {"version": "6.3.5-2611180"}], "6.3.5-261118": True})
        self.assertEqual(runner.RelabelledJson("6.3.5", "6.3.5").loads(json.dumps(report)), report)
        # Everything else corpus.py uses is the json module's own.
        self.assertIs(labels.dumps, json.dumps)
        self.assertIs(labels.JSONDecodeError, json.JSONDecodeError)

    def test_harness_programs_take_the_expected_version_from_the_harness(self):
        sys.path.insert(0, str(ROOT / "tools"))
        import corpus
        guard = f'OSPRuntime.VERSION.equals(System.getenv("{corpus.REFERENCE_VERSION_VARIABLE}"))'
        guarded = 0
        for source in sorted(runner.JAVA_SOURCES.glob("*.java")):
            text = source.read_text(encoding="utf-8")
            # No program compares the JAR's version with a literal or labels its output with one.
            self.assertNotRegex(text, r'VERSION\.equals\("', msg=source.name)
            self.assertNotRegex(text, r'Expected Tracker \d|reference_version\\?": \\?"\d', msg=source.name)
            self.assertEqual(text.count("OSPRuntime.VERSION.equals("), text.count(guard), msg=source.name)
            guarded += guard in text
        self.assertGreaterEqual(guarded, 32)
        with patch.dict(os.environ):
            corpus.expect_reference_version("6.3.5-261118")
            self.assertEqual(os.environ[corpus.REFERENCE_VERSION_VARIABLE], "6.3.5-261118")
            for invalid in ("", None, "6.3.5\0"):
                with self.assertRaises(ValueError):
                    corpus.expect_reference_version(invalid)

    def test_oracles_name_internals_of_both_references(self):
        fit = (runner.JAVA_SOURCES / "FitOracle.java").read_text(encoding="utf-8")
        self.assertIn('"$NumberField"', fit)
        self.assertIn('"$DCFNumberField"', fit)
        sampling = (runner.JAVA_SOURCES / "SamplingOracle.java").read_text(encoding="utf-8")
        self.assertIn("super((TFrame) null, (TrackerPanel) null);", sampling)
        self.assertNotIn("super(true)", sampling)

    def test_alternate_manifest_changes_only_the_jar_identity(self):
        manifest = json.loads((ROOT / "tests/corpus/manifest.json").read_text(encoding="utf-8"))
        before = json.dumps(manifest, sort_keys=True)
        alternate = runner.alternate_manifest(manifest, "built.jar", 7, "f" * 64)
        self.assertEqual(json.dumps(manifest, sort_keys=True), before)
        self.assertEqual((alternate["reference"]["file"], alternate["reference"]["bytes"], alternate["reference"]["sha256"]),
                         ("built.jar", 7, "f" * 64))
        self.assertNotIn("url", alternate["reference"])
        self.assertEqual(alternate["reference"]["version"], manifest["reference"]["version"])
        self.assertEqual(alternate["reference"]["runtime_dependencies"], manifest["reference"]["runtime_dependencies"])
        self.assertEqual(alternate["cases"], manifest["cases"])


if __name__ == "__main__":
    unittest.main()
