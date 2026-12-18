# SPDX-License-Identifier: LGPL-3.0-or-later
"""Validate a dispatch version, and prepare component release metadata."""

from __future__ import annotations

import argparse
import hashlib
import re
import shutil
import subprocess
from pathlib import Path


VERSION = re.compile(r"[0-9]+\.[0-9]+\.[0-9]+")
REQUIRED_ASSETS = {
    "modavd_extras.dll": "release-windows",
    "external_renderer_ipc.dll": "release-windows",
    "libmodavd_extras.so": "release-ubuntu-24.04",
}
MACOS_ASSET = "libmodavd_extras.dylib"
MISSING_MACOS_NOTE = (
    "这一版没有附带 macOS 库（构建机不可用） / "
    "This release does not include the macOS library (no build runner available)"
)
FRAGMENT = re.compile(r".+\.(feat|fix|change|remove)\.md")
HEADINGS = {
    "feat": ("新增", "Added"),
    "fix": ("修复", "Fixed"),
    "change": ("变更", "Changed"),
    "remove": ("移除", "Removed"),
}


def git(*args: str) -> str:
    return subprocess.check_output(["git", *args], encoding="utf-8").strip()


def version_parts(version: str) -> tuple[int, ...]:
    if not VERSION.fullmatch(version):
        raise ValueError(f"Not a three-part numeric version: {version!r}")
    return tuple(map(int, version.split(".")))


def previous_tag(tags: list[str]) -> str | None:
    numeric = [tag for tag in tags if tag.startswith("v") and VERSION.fullmatch(tag[1:])]
    # Break ties deterministically if a legacy tag used leading zeroes.
    return max(numeric, key=lambda tag: (version_parts(tag[1:]), tag), default=None)


def check_release(
    version: str, ref: str, expected_head: str, cmake_file: Path | None
) -> str | None:
    requested = version_parts(version)
    if ref != "refs/heads/main":
        raise ValueError("Dispatch the release on main.")
    if not re.fullmatch(r"[a-f0-9]{40}", expected_head) or git("rev-parse", "HEAD") != expected_head:
        raise ValueError("The checkout is not the triggering commit.")
    tags = git("tag", "--list").splitlines()
    tag = f"v{version}"
    if tag in tags:
        raise ValueError(f"Tag {tag} already exists.")
    previous = previous_tag(tags)
    if previous and requested <= version_parts(previous[1:]):
        raise ValueError(f"{tag} must be greater than {previous}.")
    if cmake_file is not None:
        versions = re.findall(
            r"(?m)^project\(ModAVDExtras VERSION ([0-9]+\.[0-9]+\.[0-9]+)(?=\s|\))",
            cmake_file.read_text(encoding="utf-8"),
        )
        if versions != [version]:
            raise ValueError(f"Expected a single project version {version} in {cmake_file}.")
    return previous


def release_notes(changelog: Path, previous_paths: set[str]) -> str:
    grouped: dict[str, list[list[str]]] = {kind: [[], []] for kind in HEADINGS}
    for path in sorted(changelog.glob("*.md"), key=lambda file: file.name.encode("utf-8")):
        match = FRAGMENT.fullmatch(path.name)
        if not match or path.name in previous_paths:
            continue
        lines = path.read_text(encoding="utf-8").splitlines()
        if len(lines) != 2 or not all(line.strip() for line in lines):
            raise ValueError(f"Expected exactly two nonempty lines in {path.name}.")
        group = grouped[match[1]]
        for i, line in enumerate(lines):
            group[i].append(line.strip())
    sections = []
    for i, language in enumerate(("简体中文", "English")):
        output = [f"## {language}"]
        for kind, headings in HEADINGS.items():
            items = grouped[kind][i]
            if items:
                output.extend(["", f"### {headings[i]}", "", *[f"- {line}" for line in items]])
        if len(output) > 1:
            sections.append("\n".join(output))
    return "\n\n".join(sections) + "\n" if sections else "无用户可见改动 / No user-visible changes\n"


def sum_assets(dist: Path, names: list[str] | None = None) -> None:
    files = sorted(dist.iterdir(), key=lambda path: path.name.encode("utf-8"))
    actual = [path.name for path in files]
    if names is not None and actual != sorted(names, key=lambda name: name.encode("utf-8")):
        raise ValueError(f"Release assets do not match expected files: {actual}")
    if not files or any(
        not path.is_file()
        or path.is_symlink()
        or not path.stat().st_size
        or path.name == "SHA256SUMS.txt"
        or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", path.name)
        for path in files
    ):
        raise ValueError("Missing or unexpected release assets.")
    with (dist / "SHA256SUMS.txt").open("xb") as sums:
        for path in files:
            with path.open("rb") as source:
                digest = hashlib.file_digest(source, "sha256").hexdigest()
            sums.write(f"{digest}  {path.name}\n".encode("ascii"))


def prepare_release_artifacts(artifacts: Path, dist: Path) -> bool:
    """Stage exact trusted job outputs; return whether the optional dylib was included."""
    sources = {name: artifacts / folder / name for name, folder in REQUIRED_ASSETS.items()}
    macos = artifacts / "release-macos-15" / MACOS_ASSET
    has_macos = macos.exists() or macos.is_symlink()
    if has_macos:
        sources[MACOS_ASSET] = macos
    for name, source in sources.items():
        if source.is_symlink() or not source.is_file() or source.stat().st_size == 0:
            raise ValueError(f"Missing or invalid release artifact: {name}")
    dist.mkdir()
    for name, source in sources.items():
        shutil.copyfile(source, dist / name)
    sum_assets(dist, list(sources))
    return has_macos


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("version")
    parser.add_argument("ref")
    parser.add_argument("sha")
    parser.add_argument("--cmake", type=Path)
    parser.add_argument("--dist", type=Path)
    parser.add_argument("--artifacts", type=Path)
    parser.add_argument("--notes", type=Path)
    parser.add_argument("--asset", action="append", default=[])
    args = parser.parse_args()
    previous = check_release(args.version, args.ref, args.sha, args.cmake)
    if args.artifacts is not None and (args.dist is None or args.notes is None or args.asset):
        parser.error("--artifacts requires --dist and --notes and cannot be combined with --asset")
    has_macos = (
        prepare_release_artifacts(args.artifacts, args.dist) if args.artifacts is not None else True
    )
    if args.notes is not None:
        previous_paths = (
            set(git("ls-tree", "-z", "--name-only", f"{previous}:changelog.d").rstrip("\0").split("\0"))
            if previous and git("ls-tree", "--name-only", previous, "changelog.d") == "changelog.d"
            else set()
        )
        notes = release_notes(Path("changelog.d"), previous_paths)
        if not has_macos:
            notes = f"{MISSING_MACOS_NOTE}\n\n{notes}"
        args.notes.write_bytes(notes.encode("utf-8"))
    if args.dist is not None and args.artifacts is None:
        sum_assets(args.dist, args.asset or None)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(str(error)) from error
