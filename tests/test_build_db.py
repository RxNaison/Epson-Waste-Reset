"""Tests for scripts/build_db.py: a committed value must survive every build."""

import contextlib
import copy
import io
import json
import sys
import tempfile
import types
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
sys.dont_write_bytecode = True

import build_db  # noqa: E402


def entry(*groups):
    return {"rkey": 8, "wkey": "Arkanoid", "rlen": 2, "wlen": 2, "mem_high": 255,
            "addresses": [a for g in groups for a in g[0]],
            "reset": [r for g in groups for r in g[1]],
            "pad_groups": [{"desc": "Main Pad Counter", "kind": "main",
                            "addresses": list(g[0]), "reset": list(g[1])} for g in groups]}


def overlay(ours, theirs):
    db = {"X": copy.deepcopy(theirs)}
    provenance = {}
    build_db.overlay_curated(db, {"X": copy.deepcopy(ours)}, provenance, {})
    return db["X"], provenance.get("X", {}).get("curated_overrides", [])


def written(body):
    return [pair for g in body["pad_groups"] for pair in zip(g["addresses"], g["reset"])]


class CuratedPadGroups(unittest.TestCase):
    def test_an_overlapping_upstream_group_is_not_added(self):
        ours = entry(([48, 49, 52], [0, 0, 94]))
        merged, diverged = overlay(ours, entry(([48, 49, 52, 53], [0, 0, 0, 0])))
        self.assertEqual(written(merged), [(48, 0), (49, 0), (52, 94)])
        self.assertTrue(any(d.startswith("pad_groups.") for d in diverged))

    def test_a_group_on_other_bytes_is_still_added(self):
        ours = entry(([48, 49], [0, 0]))
        merged, _ = overlay(ours, entry(([48, 49], [0, 0]), ([60, 61], [0, 0])))
        self.assertEqual([g["addresses"] for g in merged["pad_groups"]], [[48, 49], [60, 61]])

    def test_the_same_group_keeps_our_values_and_gains_counters(self):
        theirs = entry(([48, 49], [0, 0]))
        theirs["pad_groups"][0]["counters"] = [{"bytes": [48, 49], "max": 100}]
        merged, _ = overlay(entry(([48, 49], [0, 94])), theirs)
        self.assertEqual(written(merged), [(48, 0), (49, 94)])
        self.assertEqual(merged["pad_groups"][0]["counters"][0]["max"], 100)

    def test_ink_groups_follow_the_same_rule(self):
        ours, theirs = entry(([48], [0])), entry(([48], [0]))
        ours["ink_groups"] = [{"color": "black", "addresses": [132], "reset": [1]}]
        theirs["ink_groups"] = [{"color": "black", "addresses": [132, 133], "reset": [0, 0]}]
        merged, _ = overlay(ours, theirs)
        self.assertEqual(merged["ink_groups"], ours["ink_groups"])

    def test_counters_may_share_a_byte(self):
        ours, theirs = entry(([47, 48, 50], [0, 0, 0])), entry(([47, 48, 50], [0, 0, 0]))
        shared = {"addr": 47, "mask": 15, "weight": 254}
        ours["pad_groups"][0]["counters"] = [{"bytes": [48, shared]}]
        theirs["pad_groups"][0]["counters"] = [{"bytes": [50, shared]}]
        merged, _ = overlay(ours, theirs)
        self.assertEqual(len(merged["pad_groups"][0]["counters"]), 2)

    def test_the_summary_names_a_changed_pad_group(self):
        old = entry(([48], [0]))
        new = copy.deepcopy(old)
        new["pad_groups"].append({"addresses": [60], "reset": [0]})
        lines = build_db.diff_summary({"X": old}, {"X": new})
        self.assertIn("write-path fields changed on 1 models: X", lines)


class UnreadableCommittedFile(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.path = Path(folder.name) / "database.json"
        sources = {"reinkpy": {"stub": True}}
        self.saved = {n: getattr(build_db, n) for n in
                      ("extract_source", "assemble_base", "merge_sources", "finalize_aliases")}
        self.addCleanup(lambda: [setattr(build_db, n, f) for n, f in self.saved.items()])
        build_db.extract_source = lambda source: sources.get(source)
        build_db.assemble_base = lambda _: {"UPSTREAM": entry(([10], [0]))}
        build_db.merge_sources = lambda db, facts: ({}, {})
        build_db.finalize_aliases = lambda db, coverage: None

    def build(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = build_db.cmd_build(types.SimpleNamespace(output=str(self.path), flat=False))
        return code, out.getvalue()

    def refuses(self, text):
        self.path.write_text(text, encoding="utf-8")
        code, out = self.build()
        self.assertEqual(code, 1, text)
        self.assertIn("FATAL", out)
        self.assertEqual(self.path.read_text(encoding="utf-8"), text)

    def test_a_file_that_cannot_be_read_whole_stops_the_build(self):
        self.refuses('{"schema_version": 4, "models": {"MINE": {}')
        self.refuses("")
        self.refuses("[]")
        self.refuses('{"schema_version": 4, "models": {}}')
        self.refuses('{"schema_version": 4, "models": []}')
        self.refuses('{"schema_version": 4, "models": {"MINE": 5}}')
        self.refuses('{"schema_version": 4, "specs": {}, "models": {"MINE": {"spec": "gone"}}}')
        self.refuses('{"schema_version": 4, "models": {"MINE": {"rkey": 1}}, "keyless_models": []}')

    def test_a_good_file_keeps_its_own_models(self):
        mine = {"schema_version": 4, "specs": {}, "models": {"MINE": entry(([20], [0]))},
                "keyless_models": {"JIG": {"access": "jig"}}}
        self.path.write_text(json.dumps(mine), encoding="utf-8")
        code, out = self.build()
        self.assertEqual(code, 0, out)
        built = json.loads(self.path.read_text(encoding="utf-8"))
        self.assertEqual(sorted(built["models"]), ["MINE", "UPSTREAM"])
        self.assertEqual(built["keyless_models"], mine["keyless_models"])


class ShippedDatabase(unittest.TestCase):
    def test_no_reset_writes_a_byte_twice(self):
        models = build_db.load_committed(ROOT / "database.json")
        for name, body in models.items():
            addresses = [a for g in body.get("pad_groups") or [] for a in g["addresses"]]
            self.assertEqual(len(addresses), len(set(addresses)), name)


if __name__ == "__main__":
    unittest.main()
