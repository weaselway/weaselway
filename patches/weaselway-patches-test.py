#!/usr/bin/env python3
"""Tests for weaselway-patches.py against a throwaway upstream repository.

Run: python3 patches/weaselway-patches-test.py
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent / "weaselway-patches.py"
IDENTITY = {
    "GIT_AUTHOR_NAME": "Test",
    "GIT_AUTHOR_EMAIL": "test@example.com",
    "GIT_AUTHOR_DATE": "2026-01-01T00:00:00Z",
    "GIT_COMMITTER_NAME": "Test",
    "GIT_COMMITTER_EMAIL": "test@example.com",
    "GIT_COMMITTER_DATE": "2026-01-01T00:00:00Z",
    "GIT_CONFIG_GLOBAL": os.devnull,
    "GIT_CONFIG_NOSYSTEM": "1",
}


class PatchesTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp())
        self.up = self.tmp / "up"
        self.root = self.tmp / "root"
        self.env = {
            **os.environ,
            **IDENTITY,
            "WEASELWAY_PATCHES_ROOT": str(self.root),
            "WEASELWAY_PATCHES_CACHE": str(self.tmp / "cache"),
        }
        # the tests fetch from their local upstream
        self.env.pop("WEASELWAY_PATCHES_OFFLINE", None)
        self.git("init", "-q", "-b", "main", str(self.up), cwd=self.tmp)
        self.write_lines({})
        self.commit("base")
        self.git("tag", "v1.0")
        self.write_lines({15: "fifteen 1.1"})
        self.commit("upstream 1.1")
        self.git("tag", "v1.1")
        self.git("branch", "release-1", "v1.1")
        self.write_lines({15: "fifteen 1.1", 5: "five main"})
        self.commit("upstream main work")
        (self.root / "demo").mkdir(parents=True)
        project = {
            "upstream": f"file://{self.up}",
            "branch": "main",
            "tag": "v{version}",
            "unit": 2,
            "series": [
                {"name": "main", "base": self.head()},
                {"name": "1.1", "base": "v1.1", "since": "1.0", "until": "1.2"},
            ],
        }
        (self.root / "demo" / "project.json").write_text(json.dumps(project))

    def tearDown(self) -> None:
        subprocess.run(["rm", "-rf", str(self.tmp)], check=True)

    # --- helpers

    def git(self, *args: str, cwd: Path | None = None) -> str:
        r = subprocess.run(["git", *args], cwd=cwd or self.up, env=self.env, text=True, capture_output=True, check=True)
        return r.stdout.strip()

    def head(self) -> str:
        return self.git("rev-parse", "HEAD")

    def write_lines(self, changes: dict[int, str]) -> None:
        lines = [changes.get(i, f"line {i}") for i in range(1, 21)]
        (self.up / "f.txt").write_text("\n".join(lines) + "\n")

    def commit(self, message: str) -> None:
        self.git("add", "f.txt")
        self.git("commit", "-q", "-m", message)

    def run_script(self, *args: str, rc: int = 0) -> subprocess.CompletedProcess[str]:
        r = subprocess.run(
            [sys.executable, str(SCRIPT), *args], env=self.env, text=True, capture_output=True, check=False
        )
        self.assertEqual(r.returncode, rc, f"{args}: {r.stdout}\n{r.stderr}")
        return r

    def make_patch(self, base: str, changes: dict[int, str], subject: str) -> Path:
        """A format-patch file of a commit on base, made in a scratch clone."""
        work = self.tmp / "scratch"
        subprocess.run(["rm", "-rf", str(work)], check=True)
        self.git("clone", "-q", str(self.up), str(work), cwd=self.tmp)
        self.git("checkout", "-q", "--detach", base, cwd=work)
        lines = (work / "f.txt").read_text().splitlines()
        for number, text in changes.items():
            lines[number - 1] = text
        (work / "f.txt").write_text("\n".join(lines) + "\n")
        self.git("commit", "-q", "-am", subject, cwd=work)
        out = self.tmp / "out"
        self.git("format-patch", "-1", "-o", str(out), cwd=work)
        return max(out.glob("*.patch"))

    def subjects(self, series: str) -> list[str]:
        return [
            line.removeprefix("Subject: [PATCH] ")
            for f in sorted((self.root / "demo" / series).glob("*.patch"))
            for line in f.read_text().splitlines()
            if line.startswith("Subject:")
        ]

    def project(self) -> dict[str, object]:
        data: dict[str, object] = json.loads((self.root / "demo" / "project.json").read_text())
        return data

    def index(self) -> dict[str, object]:
        data: dict[str, object] = json.loads((self.root / "index.json").read_text())
        return data

    # --- tests

    def test_import_sync_and_round_trip(self) -> None:
        patch = self.make_patch("main", {3: "three ours"}, "fix three")
        self.run_script("import", "demo", str(patch), "--why", "a test")
        self.assertEqual(self.subjects("main"), ["fix three"])
        self.run_script("sync")
        self.assertEqual(self.subjects("1.1"), ["fix three"])
        files = self.index()["demo"]["series"][0]["patches"]  # type: ignore[index]
        self.assertEqual([f["file"] for f in files], ["demo/1.1/0001-fix-three.patch"])
        before = (self.root / "demo/1.1/0001-fix-three.patch").read_bytes()
        self.run_script("checkout", "demo", "1.1")
        self.run_script("export", "demo", "1.1")
        self.assertEqual((self.root / "demo/1.1/0001-fix-three.patch").read_bytes(), before)
        self.assertEqual(self.project()["patches"], [{"subject": "fix three", "why": "a test"}])

    def test_conflict_then_continue(self) -> None:
        patch = self.make_patch("main", {5: "five ours"}, "fix five")
        self.run_script("import", "demo", str(patch))
        r = self.run_script("sync", rc=2)
        self.assertIn("fix five", r.stderr)
        self.run_script("sync", rc=1)  # refuses while stopped
        wt = self.tmp / "cache/work/demo/1.1"
        lines = [f"line {i}" for i in range(1, 21)]
        lines[4], lines[14] = "five ours", "fifteen 1.1"
        (wt / "f.txt").write_text("\n".join(lines) + "\n")
        self.git("add", "f.txt", cwd=wt)
        self.run_script("continue")
        self.assertEqual(self.subjects("1.1"), ["fix five"])
        self.run_script("status")

    def test_conflict_then_skip(self) -> None:
        patch = self.make_patch("main", {5: "five ours"}, "fix five")
        self.run_script("import", "demo", str(patch))
        self.run_script("sync", rc=2)
        self.run_script("skip", "demo", "1.1", "fix five", "--why", "not needed")
        self.assertEqual(self.subjects("1.1"), [])
        self.assertEqual(self.project()["skips"], [{"series": "1.1", "subject": "fix five", "why": "not needed"}])
        self.run_script("sync")  # stays skipped

    def test_skip_after_a_clean_apply_drops_the_patch_on_port(self) -> None:
        self.run_script("import", "demo", str(self.make_patch("main", {3: "three ours"}, "fix three")))
        self.run_script("skip", "demo", "main", "fix three", "--why", "upstream has it another way")
        self.assertEqual(self.subjects("main"), ["fix three"])  # skip alone keeps the file
        self.run_script("port", "demo", "HEAD")
        self.assertEqual(self.subjects("main"), [])

    def test_bounds_in_index(self) -> None:
        patch = self.make_patch("main", {3: "three ours"}, "fix three")
        self.run_script("import", "demo", str(patch), "--since", "1.1")
        self.run_script("sync")
        files = self.index()["demo"]["series"][0]["patches"]  # type: ignore[index]
        self.assertEqual(files[0]["since"], "1.1")
        self.run_script("bound", "demo", "fix three", "--until", "1.0")
        self.run_script("status")

    def test_check_clean(self) -> None:
        self.run_script("check")

    def test_point_release_with_our_fix_sets_until(self) -> None:
        patch = self.make_patch("main", {3: "three ours"}, "fix three")
        self.run_script("import", "demo", str(patch))
        self.run_script("sync")
        # Upstream releases 1.1.1 with the same change.
        self.git("checkout", "-q", "release-1")
        self.write_lines({15: "fifteen 1.1", 3: "three ours"})
        self.commit("upstream fix three")
        self.git("tag", "v1.1.1")
        self.git("checkout", "-q", "main")
        r = self.run_script("check", "--json", rc=1)
        self.assertEqual([f["ref"] for f in json.loads(r.stdout)], ["v1.1.1"])
        self.run_script("update")
        self.assertEqual(self.subjects("1.1"), [])
        self.assertEqual(self.project()["patches"][0]["until"], "1.1.1")  # type: ignore[index]
        series = {s["name"]: s for s in self.project()["series"]}  # type: ignore[attr-defined]
        self.assertEqual(series["1.1"]["base"], "v1.1.1")
        self.assertEqual(self.subjects("main"), ["fix three"])  # main is upstream main, it still needs it
        self.run_script("check")

    def test_new_minor_release_gets_a_series(self) -> None:
        patch = self.make_patch("main", {3: "three ours"}, "fix three")
        self.run_script("import", "demo", str(patch))
        self.git("tag", "v1.2.0")
        r = self.run_script("check", rc=1)
        self.assertIn("no series covers 1.2", r.stdout)
        self.run_script("update")
        series = {s["name"]: s for s in self.project()["series"]}  # type: ignore[attr-defined]
        self.assertEqual(series["1.2"], {"name": "1.2", "base": "v1.2.0", "since": "1.2", "until": "1.3"})
        self.assertEqual(self.subjects("1.2"), ["fix three"])
        self.assertEqual(self.subjects("1.1"), ["fix three"])
        self.run_script("check")

    def test_exclude_ignores_beta_tags(self) -> None:
        self.git("tag", "v1.2.90")
        r = self.run_script("check", rc=1)
        self.assertIn("no series covers 1.2", r.stdout)
        project = self.project()
        project["exclude"] = r"\.9\d$"
        (self.root / "demo" / "project.json").write_text(json.dumps(project))
        self.run_script("check")

    def test_update_splits_a_wide_series_from_the_newer_side(self) -> None:
        self.run_script("import", "demo", str(self.make_patch("main", {5: "five ours"}, "fix five")))
        project = self.project()
        project["series"][1]["until"] = "1.4"  # type: ignore[index]
        (self.root / "demo" / "project.json").write_text(json.dumps(project))
        patch = self.make_patch("v1.1", {5: "five ours"}, "fix five")
        self.run_script("import", "demo", str(patch), "--series", "1.1")
        # 1.2 and 1.3 have main's line five, which the 1.1 patch does not apply to.
        self.git("tag", "v1.2.0")
        self.write_lines({15: "fifteen 1.1", 5: "five main", 8: "eight 1.3"})
        self.commit("upstream 1.3")
        self.git("tag", "v1.3.0")
        self.run_script("update")
        series = {s["name"]: (s["base"], s.get("until")) for s in self.project()["series"]}  # type: ignore[attr-defined]
        self.assertEqual(series["1.3"], ("v1.3.0", "1.4"))
        self.assertEqual(series["1.2"], ("v1.2.0", "1.3"))
        self.assertEqual(series["1.1"], ("v1.1", "1.2"))
        for name in ("1.1", "1.2", "1.3"):
            self.assertEqual(self.subjects(name), ["fix five"])
        self.run_script("check")

    def test_update_reports_conflicts(self) -> None:
        patch = self.make_patch("main", {5: "five ours"}, "fix five")
        self.run_script("import", "demo", str(patch))
        self.run_script("skip", "demo", "1.1", "fix five", "--why", "x")
        # Upstream main changes the patched line again.
        self.write_lines({15: "fifteen 1.1", 5: "five main 2"})
        self.commit("upstream main changes five")
        report = self.tmp / "report.json"
        self.run_script("update", "--report", str(report))
        data = json.loads(report.read_text())
        self.assertEqual([c["ref"] for c in data["conflicts"]], ["HEAD"])
        self.assertEqual(data["conflicts"][0]["patch"], "fix five")
        self.run_script("status")  # nothing left stopped


if __name__ == "__main__":
    unittest.main()
