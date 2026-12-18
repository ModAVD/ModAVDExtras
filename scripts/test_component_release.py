from __future__ import annotations

import hashlib
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import component_release as release


class ComponentReleaseTests(unittest.TestCase):
    def test_numeric_tag_order_ignores_mirrors_and_legacy_tags(self):
        names = ["v1.9.9", "upstream-v10.0.0", "ksu-src-v11.0.0", "v1.10.0", "v20.0.0-beta.1"]
        self.assertEqual("v1.10.0", release.previous_tag(names))
        self.assertIsNone(release.previous_tag(["v1", "upstream-v2.0.0"]))

    def test_version_dispatch_checks(self):
        sha = "a" * 40
        with tempfile.TemporaryDirectory() as temp:
            cmake = Path(temp) / "CMakeLists.txt"
            cmake.write_text("project(ModAVDExtras VERSION 1.10.1 LANGUAGES C)\n", encoding="utf-8")
            with mock.patch.object(release, "git", side_effect=[sha, "v1.9.9\nv1.10.0"]):
                self.assertEqual("v1.10.0", release.check_release("1.10.1", "refs/heads/main", sha, cmake))
            for invalid in ("v1.10.1", "1.2", "1.10.1\n", "1.2.3-beta"):
                with self.subTest(invalid=invalid), self.assertRaisesRegex(ValueError, "numeric"):
                    release.check_release(invalid, "refs/heads/main", sha, cmake)
            with self.assertRaisesRegex(ValueError, "on main"):
                release.check_release("1.10.1", "refs/heads/topic", sha, cmake)
            with mock.patch.object(release, "git", return_value="b" * 40):
                with self.assertRaisesRegex(ValueError, "triggering commit"):
                    release.check_release("1.10.1", "refs/heads/main", sha, cmake)
            with mock.patch.object(release, "git", side_effect=[sha, "v1.10.1"]):
                with self.assertRaisesRegex(ValueError, "already exists"):
                    release.check_release("1.10.1", "refs/heads/main", sha, cmake)
            with mock.patch.object(release, "git", side_effect=[sha, "v1.10.0"]):
                with self.assertRaisesRegex(ValueError, "must be greater"):
                    release.check_release("1.9.9", "refs/heads/main", sha, cmake)
            with mock.patch.object(release, "git", side_effect=[sha, ""]):
                with self.assertRaisesRegex(ValueError, "project version"):
                    release.check_release("1.10.2", "refs/heads/main", sha, cmake)
            with mock.patch.object(release, "git", side_effect=[sha, "upstream-v80.0.0"]):
                self.assertIsNone(release.check_release("1.0.0", "refs/heads/main", sha, None))

    def test_notes_are_bilingual_and_only_include_new_paths(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            (directory / "README.md").write_bytes(b"documentation\n")
            previous = "已发布.fix.md"
            (directory / previous).write_text("旧\nOld\n", encoding="utf-8")
            (directory / "z.remove.md").write_text("移除\nLast\n", encoding="utf-8")
            (directory / "a.feat.md").write_text("新增\nFirst\n", encoding="utf-8")
            result = release.release_notes(directory, {previous})
            self.assertNotIn("Old", result)
            self.assertLess(result.index("- 新增"), result.index("- 移除"))
            self.assertLess(result.index("- 移除"), result.index("- First"))
            self.assertLess(result.index("- First"), result.index("- Last"))
            self.assertEqual(
                "无用户可见改动 / No user-visible changes\n",
                release.release_notes(directory, {previous, "a.feat.md", "z.remove.md"}),
            )

    def test_malformed_fragment_fails_instead_of_truncating_notes(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            (directory / "bad.fix.md").write_bytes(b"Only one line\n")
            with self.assertRaisesRegex(ValueError, "exactly two"):
                release.release_notes(directory, set())

    def test_checksums_are_sorted_lf_and_include_all_assets(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            data = {"z.ko": b"ko", "A.env": b"env", "b.dll": b"dll"}
            for name, value in data.items():
                (directory / name).write_bytes(value)
            release.sum_assets(directory, list(data))
            expected = "".join(
                f"{hashlib.sha256(data[name]).hexdigest()}  {name}\n" for name in sorted(data)
            ).encode("ascii")
            self.assertEqual(expected, (directory / "SHA256SUMS.txt").read_bytes())

    def test_missing_and_empty_assets_cannot_get_a_manifest(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            (directory / "present.ko").write_bytes(b"ko")
            with self.assertRaisesRegex(ValueError, "expected files"):
                release.sum_assets(directory, ["present.ko", "missing.ko"])
            (directory / "empty.ko").touch()
            with self.assertRaisesRegex(ValueError, "unexpected release assets"):
                release.sum_assets(directory)
            self.assertFalse((directory / "SHA256SUMS.txt").exists())

    def _stage_and_run_release(self, temp: str, *, macos: bool, missing: str | None = None):
        p = Path(temp)
        artifacts = p / "artifacts"
        expected = dict(release.REQUIRED_ASSETS)
        if macos:
            expected[release.MACOS_ASSET] = "release-macos-15"
        for name, folder in expected.items():
            if name == missing:
                continue
            path = artifacts / folder / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(name.encode("ascii"))
        dist = p / "dist"
        notes = p / "notes.md"
        sha = "a" * 40
        args = [
            "component_release.py", "1.0.0", "refs/heads/main", sha,
            "--artifacts", str(artifacts), "--dist", str(dist), "--notes", str(notes),
        ]
        with (
            mock.patch.object(sys, "argv", args),
            mock.patch.object(release, "git", side_effect=[sha, ""]),
            mock.patch.object(release, "release_notes", return_value="Fixture notes\n"),
        ):
            release.main()
        return dist, notes.read_text(encoding="utf-8"), set(expected)

    def test_release_without_mac_bundles_only_required_assets_and_notes_omission(self):
        for macos in (False, True):
            with self.subTest(macos=macos), tempfile.TemporaryDirectory() as temp:
                dist, notes, names = self._stage_and_run_release(temp, macos=macos)
                self.assertEqual(names | {"SHA256SUMS.txt"}, {p.name for p in dist.iterdir()})
                self.assertEqual(
                    "".join(f"{hashlib.sha256(n.encode('ascii')).hexdigest()}  {n}\n"
                            for n in sorted(names)).encode("ascii"),
                    (dist / "SHA256SUMS.txt").read_bytes(),
                )
                self.assertEqual(not macos, release.MISSING_MACOS_NOTE in notes)

    def test_release_with_missing_required_artifact_fails_before_output(self):
        for missing in release.REQUIRED_ASSETS:
            with self.subTest(missing=missing), tempfile.TemporaryDirectory() as temp:
                with self.assertRaisesRegex(ValueError, "Missing or invalid release artifact:"):
                    self._stage_and_run_release(temp, macos=True, missing=missing)
                self.assertFalse((Path(temp) / "dist").exists())
                self.assertFalse((Path(temp) / "notes.md").exists())

    def test_present_but_empty_optional_asset_is_not_published(self):
        with tempfile.TemporaryDirectory() as temp:
            p = Path(temp)
            artifacts = p / "artifacts"
            for name, folder in release.REQUIRED_ASSETS.items():
                path = artifacts / folder / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b"fixture")
            macos = artifacts / "release-macos-15" / release.MACOS_ASSET
            macos.parent.mkdir()
            macos.touch()
            with self.assertRaisesRegex(ValueError, "libmodavd_extras"):
                release.prepare_release_artifacts(artifacts, p / "dist")
            self.assertFalse((p / "dist").exists())


if __name__ == "__main__":
    unittest.main()
