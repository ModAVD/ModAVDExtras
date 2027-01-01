"""Offline release-tag integration fixtures; all Git writes are temporary."""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import tag_release as release


class TagReleaseTest(unittest.TestCase):
    def setUp(self):
        start = Path.cwd()
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        os.chdir(temp.name)
        self.addCleanup(os.chdir, start)
        self.git("init", "--quiet", "-b", "main")
        self.git("config", "user.name", "Tag Fixture")
        self.git("config", "user.email", "fixture@example.invalid")
        self.git("config", "commit.gpgsign", "false")
        self.git("config", "tag.gpgsign", "false")
        self.git("commit", "--quiet", "--allow-empty", "-m", "root")
        self.git("tag", "v1.0.0")
        self.git("commit", "--quiet", "--allow-empty", "-m", "candidate")
        self.head = self.git("rev-parse", "HEAD")
        self.git("update-ref", "refs/remotes/origin/main", self.head)
        self.git("tag", "-a", "v1.1.0", "-m", "fixture")

    @staticmethod
    def git(*args):
        return subprocess.check_output(["git", *args], encoding="utf-8").strip()

    def valid(self, tag="v1.1.0", ref="refs/tags/v1.1.0", sha=None):
        return release.validate(tag, ref, sha or self.head)

    def test_existing_tag_and_annotated_tag_object(self):
        tag_object = self.git("rev-parse", "refs/tags/v1.1.0")
        self.assertNotEqual(tag_object, self.head)
        self.assertEqual(self.valid(), (self.head, "v1.0.0"))
        self.assertEqual(self.valid(sha=tag_object), (self.head, "v1.0.0"))

    def test_bad_format_and_wrong_ref(self):
        for bad in ("v1.1.0-rc", "v01.4.1", "v1.04.1", "v1.4.01"):
            with self.subTest(bad=bad), self.assertRaisesRegex(ValueError, "numeric"):
                self.valid(tag=bad)
        with self.assertRaisesRegex(ValueError, "triggering event"):
            self.valid(ref="refs/heads/main")
        with self.assertRaisesRegex(ValueError, "triggering event"):
            self.valid(tag="v1.0.0")

    def test_missing_ref_and_wrong_commit(self):
        with self.assertRaises((ValueError, subprocess.CalledProcessError)):
            self.valid("v1.2.0", "refs/tags/v1.2.0")
        with self.assertRaisesRegex(ValueError, "do not match"):
            self.valid(sha=self.git("rev-parse", "HEAD^"))

    def test_tag_target_not_on_origin_main(self):
        self.git("update-ref", "refs/remotes/origin/main", self.git("rev-parse", "HEAD^"))
        with self.assertRaisesRegex(ValueError, "ancestor"):
            self.valid()

    def test_not_newer_than_other_numeric_tags(self):
        self.git("tag", "upstream-v99.0.0")
        self.git("tag", "v99.0.0-rc")
        self.assertEqual(self.valid(), (self.head, "v1.0.0"))
        self.git("tag", "v1.11.0", "HEAD^")
        with self.assertRaisesRegex(ValueError, "greater"):
            self.valid()

    def test_any_order_allows_an_older_tag_but_keeps_the_other_checks(self):
        root = self.git("rev-parse", "HEAD^")

        def older(**options):
            return release.validate("v1.0.0", "refs/heads/main", self.head, dispatch=True, **options)

        with self.assertRaisesRegex(ValueError, "greater"):
            older()
        self.assertEqual(older(any_order=True), (root, None))
        self.git("tag", "-f", "v1.0.0", self.git("commit-tree", "HEAD^{tree}", "-m", "side"))
        with self.assertRaisesRegex(ValueError, "ancestor"):
            older(any_order=True)

    def test_tagged_ancestor_can_release_when_main_advances(self):
        self.git("commit", "--quiet", "--allow-empty", "-m", "new main")
        self.git("update-ref", "refs/remotes/origin/main", "HEAD")
        self.git("checkout", "--quiet", "--detach", self.head)
        self.assertEqual(self.valid(), (self.head, "v1.0.0"))

    def test_manual_dispatch_binds_main_event_and_existing_tag_target(self):
        self.git("commit", "--quiet", "--allow-empty", "-m", "new main")
        dispatch_head = self.git("rev-parse", "HEAD")
        self.git("update-ref", "refs/remotes/origin/main", dispatch_head)
        self.assertEqual(
            release.validate("v1.1.0", "refs/heads/main", dispatch_head, dispatch=True),
            (self.head, "v1.0.0"),
        )
        with self.assertRaisesRegex(ValueError, "triggering event"):
            release.validate("v1.1.0", "refs/heads/side", dispatch_head, dispatch=True)
        with self.assertRaisesRegex(ValueError, "do not match"):
            release.validate("v1.1.0", "refs/heads/main", self.head, dispatch=True)

    def test_remote_existing_and_peeled_exact_commit(self):
        ref = "refs/tags/v1.1.0"
        tag_object = self.git("rev-parse", ref)
        with patch.object(release, "git", return_value=f"{tag_object}\t{ref}\n{self.head}\t{ref}^{{}}"):
            release.remote_verify("v1.1.0", self.head)
            with self.assertRaisesRegex(ValueError, "different commit"):
                release.remote_verify("v1.1.0", tag_object)
        with patch.object(release, "git", return_value=""):
            with self.assertRaisesRegex(ValueError, "absent"):
                release.remote_verify("v1.1.0", self.head)

    def test_remote_order_rechecked_just_before_publish(self):
        ref = "refs/tags/v1.1.0"
        rows = f"{self.head}\t{ref}\n{self.head}\trefs/tags/v1.2.0"
        with patch.object(release, "git", return_value=rows):
            with self.assertRaisesRegex(ValueError, "no longer exceeds"):
                release.remote_verify("v1.1.0", self.head, check_order=True)
            release.remote_verify("v1.1.0", self.head)

    def test_tag_version_code_and_manifest_injection(self):
        self.assertEqual(release.android_code("v1.4.0"), 10400)
        with self.assertRaisesRegex(ValueError, "represented"):
            release.android_code("v1.100.0")
        manifest = Path("AndroidManifest.xml")
        manifest.write_text(
            '<manifest xmlns:android="http://schemas.android.com/apk/res/android" '
            'package="com.modavd.applist" android:versionCode="5" android:versionName="1.4.0"/>',
            encoding="utf-8",
        )
        release.set_android_version(manifest, "v1.4.1")
        self.assertIn('android:versionCode="10401"', manifest.read_text("utf-8"))
        self.assertIn('android:versionName="1.4.1"', manifest.read_text("utf-8"))


if __name__ == "__main__":
    unittest.main()
