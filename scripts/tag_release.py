"""Validate and verify an existing component release tag; never write a ref."""
from __future__ import annotations

import argparse
import re
import subprocess
from pathlib import Path
from xml.etree import ElementTree as ET

TAG = re.compile(r"v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)")
SHA = re.compile(r"[0-9a-f]{40}")
ANDROID = "{http://schemas.android.com/apk/res/android}"


def git(*args: str) -> str:
    return subprocess.check_output(["git", *args], encoding="utf-8").strip()


def version_key(tag: str) -> tuple[int, ...]:
    return tuple(map(int, tag[1:].split(".")))


def previous_tag(tag: str, tags: list[str], reachable: list[str], target: str) -> str | None:
    others = [name for name in tags if name != tag and TAG.fullmatch(name)]
    if others and version_key(tag) <= max(map(version_key, others)):
        raise ValueError(f"{tag} must be greater than every other numeric tag")
    # Keep HostIME's older, numerically higher historic tag from becoming the
    # notes cutoff. Use the nearest reachable previous release in Git history.
    patterns = [arg for name in reachable if name in others for arg in ("--match", name)]
    return git("describe", "--tags", "--abbrev=0", *patterns, target) if patterns else None


def validate(tag: str, event_ref: str, event_sha: str, *, dispatch: bool = False,
             any_order: bool = False) -> tuple[str, str | None]:
    if not TAG.fullmatch(tag):
        raise ValueError("Expected a numeric vX.Y.Z tag")
    ref = f"refs/tags/{tag}"
    if event_ref != ("refs/heads/main" if dispatch else ref) or not SHA.fullmatch(event_sha):
        raise ValueError("Tag does not match the triggering event ref/SHA")
    if git("show-ref", "--hash", "--verify", ref) == "":
        raise ValueError(f"Tag {tag} must already exist")
    target = git("rev-parse", "--verify", f"{ref}^{{commit}}")
    head = git("rev-parse", "HEAD")
    if git("rev-parse", f"{event_sha}^{{commit}}") != head or (not dispatch and head != target):
        raise ValueError("Event SHA, tag target and checkout do not match")
    belongs = subprocess.run(
        ["git", "merge-base", "--is-ancestor", target, "refs/remotes/origin/main"], check=False
    )
    if belongs.returncode:
        raise ValueError("Tag target must be an ancestor of origin/main")
    if any_order:
        return target, None
    return target, previous_tag(
        tag, git("tag", "--list").splitlines(), git("tag", "--list", "--merged", target).splitlines(), target
    )


def remote_verify(tag: str, expected: str, *, check_order: bool = False) -> None:
    if not TAG.fullmatch(tag) or not SHA.fullmatch(expected):
        raise ValueError("Invalid expected tag or commit")
    ref = f"refs/tags/{tag}"
    patterns = () if check_order else (ref, f"{ref}^{{}}")
    rows = dict((name, sha) for sha, name in (
        line.split("\t") for line in git("ls-remote", "--tags", "origin", *patterns).splitlines()
    ))
    if ref not in rows or rows.get(f"{ref}^{{}}", rows[ref]) != expected:
        raise ValueError("Release tag is absent or points to a different commit")
    if check_order:
        others = [
            name.removeprefix("refs/tags/") for name in rows
            if name.startswith("refs/tags/") and name != ref
            and TAG.fullmatch(name.removeprefix("refs/tags/"))
        ]
        if others and version_key(tag) <= max(map(version_key, others)):
            raise ValueError(f"{tag} no longer exceeds every other numeric tag")


def android_code(tag: str) -> int:
    if not TAG.fullmatch(tag):
        raise ValueError("Expected a numeric vX.Y.Z tag")
    major, minor, patch = version_key(tag)
    code = major * 10000 + minor * 100 + patch
    if minor >= 100 or patch >= 100 or not 1 <= code <= 2_100_000_000:
        raise ValueError("Tag cannot be represented as an Android versionCode")
    return code


def set_android_version(path: Path, tag: str) -> None:
    code = android_code(tag)
    ET.register_namespace("android", ANDROID[1:-1])
    doc = ET.parse(path)
    doc.getroot().set(ANDROID + "versionName", tag[1:])
    doc.getroot().set(ANDROID + "versionCode", str(code))
    doc.write(path, encoding="utf-8", xml_declaration=True)


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest="command", required=True)
    check = sub.add_parser("check")
    check.add_argument("tag")
    check.add_argument("ref")
    check.add_argument("sha")
    check.add_argument("--output", type=Path, required=True)
    check.add_argument("--dispatch", action="store_true")
    check.add_argument("--any-order", action="store_true", help="allow newer tags; no previous tag is reported")
    check.add_argument("--launcher-apk", action="store_true")
    check.add_argument("--android", action="store_true")
    verify = sub.add_parser("verify-remote")
    verify.add_argument("tag")
    verify.add_argument("commit")
    verify.add_argument("--check-order", action="store_true")
    android = sub.add_parser("android-version")
    android.add_argument("tag")
    android.add_argument("manifest", type=Path)
    args = p.parse_args()
    try:
        if args.command == "check":
            commit, previous = validate(args.tag, args.ref, args.sha, dispatch=args.dispatch,
                                        any_order=args.any_order)
            code = android_code(args.tag) if args.android or args.launcher_apk else None
            with args.output.open("a", encoding="utf-8", newline="\n") as out:
                out.write(
                    f"tag={args.tag}\nversion={args.tag[1:]}\ncommit={commit}\nprevious={previous or ''}\n"
                )
                if args.launcher_apk:
                    out.write(f"apk=com.modavd.applist_{code}.apk\n")
        elif args.command == "verify-remote":
            remote_verify(args.tag, args.commit, check_order=args.check_order)
        else:
            set_android_version(args.manifest, args.tag)
    except (ValueError, OSError, subprocess.CalledProcessError, ET.ParseError) as error:
        p.exit(1, f"Release tag validation failed: {error}\n")


if __name__ == "__main__":
    main()
