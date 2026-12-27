# SPDX-License-Identifier: LGPL-3.0-or-later
"""CI-only download and install of fixed official Android SDK archives."""
import hashlib
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import urllib.request
from urllib.parse import urljoin
from xml.dom import minidom
import zipfile


HERE = Path(__file__).resolve().parent
OUT = Path(os.environ["RUNNER_TEMP"]) / "extras-e2e"


def catalog_record(spec):
    """For the initial lock receipt, authenticate archive bytes against the public SDK catalog."""
    with urllib.request.urlopen(spec["catalog"], timeout=60) as response:
        dom = minidom.parse(response)
    name = spec["url"].rsplit("/", 1)[-1]
    for package in dom.getElementsByTagName("remotePackage"):
        if package.getAttribute("path") != spec["package"]:
            continue
        for archive in package.getElementsByTagName("archive"):
            complete = archive.getElementsByTagName("complete")
            if not complete:
                continue
            urls = complete[0].getElementsByTagName("url")
            if not urls or urljoin(spec["catalog"], urls[0].firstChild.data) != spec["url"]:
                continue
            checksum = complete[0].getElementsByTagName("checksum")[0]
            size = int(complete[0].getElementsByTagName("size")[0].firstChild.data)
            # Keep the actual local-package descriptor, not the full catalog
            # or its licenses. The installation uses the SDK platform's
            # original android-sdk-license from the runner.
            local = minidom.Document()
            pkg = local.createElement("localPackage")
            pkg.setAttribute("xmlns:xsi", "http://www.w3.org/2001/XMLSchema-instance")
            pkg.setAttribute("path", spec["package"])
            pkg.setAttribute("obsolete", "false")
            for child in package.childNodes:
                if child.nodeType == child.ELEMENT_NODE and child.localName in (
                        "type-details", "revision", "display-name", "uses-license", "dependencies"):
                    pkg.appendChild(local.importNode(child, True))
            local.appendChild(pkg)
            return {"catalog_digest": checksum.firstChild.data.strip(),
                    "catalog_algorithm": checksum.getAttribute("type") or "sha1",
                    "size": size, "package_xml": pkg.toxml()}
    raise RuntimeError(f"EMULATOR VERSION CHANGED: catalog has no fixed archive {name}")


def download(spec, destination, initial):
    meta = catalog_record(spec) if initial else spec
    sha256 = hashlib.sha256()
    catalog_hash = hashlib.new(meta.get("catalog_algorithm", "sha1"))
    size = 0
    with urllib.request.urlopen(spec["url"], timeout=120) as response, destination.open("wb") as target:
        while chunk := response.read(1024 * 1024):
            target.write(chunk)
            sha256.update(chunk)
            catalog_hash.update(chunk)
            size += len(chunk)
    digest = sha256.hexdigest()
    if size != meta["size"] or catalog_hash.hexdigest().lower() != meta["catalog_digest"].lower():
        raise RuntimeError(f"SDK ARCHIVE INTEGRITY FAILURE: {spec['url']} (size or catalog digest)")
    if not initial and digest != spec["sha256"]:
        raise RuntimeError(f"SDK ARCHIVE INTEGRITY FAILURE: SHA-256 for {spec['url']}")
    with zipfile.ZipFile(destination) as archive:
        roots = {Path(item.filename).parts[0] for item in archive.infolist() if item.filename}
        if roots != {spec["root"]} or any(Path(item.filename).is_absolute() or ".." in Path(item.filename).parts
                                          for item in archive.infolist()):
            raise RuntimeError(f"SDK ARCHIVE LAYOUT CHANGED: {spec['url']}")
        properties = archive.read(spec["root"] + "/source.properties").decode()
        revision = next(line.split("=", 1)[1].strip() for line in properties.splitlines()
                        if line.startswith("Pkg.Revision="))
        if revision != spec["revision"]:
            raise RuntimeError(f"EMULATOR VERSION CHANGED: {spec['package']} {revision}, expected {spec['revision']}")
    result = dict(spec, sha256=digest, size=size, catalog_digest=meta["catalog_digest"],
                  catalog_algorithm=meta["catalog_algorithm"], package_xml=meta["package_xml"])
    print(f"SDK ARCHIVE VERIFIED {spec['package']} revision={revision} sha256={digest} bytes={size}", flush=True)
    return result


def local_metadata(host, spec):
    # sdkmanager already installed API 35 under its normal SDK license. Preserve
    # that actual official license/reference in the manually installed package
    # descriptor. Use the local repository namespace, not the remote catalog root.
    package = minidom.parseString(spec["package_xml"]).documentElement
    ref = package.getElementsByTagName("uses-license")[0].getAttribute("ref")
    platform = minidom.parse(str(host / "platforms" / "android-35" / "package.xml"))
    license_node = next(node for node in platform.getElementsByTagName("license")
                        if node.getAttribute("id") == ref)
    doc = minidom.Document()
    root = doc.createElement("common:repository")
    for prefix, uri in {
        "common": "http://schemas.android.com/repository/android/common/01",
        "generic": "http://schemas.android.com/repository/android/generic/01",
        "sys-img": "http://schemas.android.com/sdk/android/repo/sys-img2/01",
        "xsi": "http://www.w3.org/2001/XMLSchema-instance",
    }.items():
        root.setAttribute("xmlns:" + prefix, uri)
    doc.appendChild(root)
    root.appendChild(doc.importNode(license_node, True))
    root.appendChild(doc.importNode(package, True))
    return doc.toxml()


def main():
    if os.environ.get("GITHUB_ACTIONS") != "true" or os.environ.get("RUNNER_OS") != "Linux":
        raise RuntimeError("SDK preparation is CI-only")
    host, sdk = map(Path, sys.argv[1:])
    lock = json.loads((HERE / "sdk-lock.json").read_text())
    initial = not all(spec["sha256"] for spec in lock.values())
    OUT.mkdir(parents=True, exist_ok=True)
    archives = OUT / "archives"
    archives.mkdir(exist_ok=True)
    verified = {}
    for key, spec in lock.items():
        dest = archives / spec["url"].rsplit("/", 1)[-1]
        verified[key] = download(spec, dest, initial)
    (OUT / "sdk-pin-receipt.json").write_text(json.dumps(verified, indent=2) + "\n")
    if initial:
        raise RuntimeError("SDK PIN INCOMPLETE: record verified SHA-256 values before running tests")
    sdk.mkdir()
    for part in ("platform-tools", "platforms", "build-tools", "licenses"):
        if (host / part).exists():
            (sdk / part).symlink_to(host / part, target_is_directory=True)
    # avdmanager discovers its SDK from the physical command-line-tools
    # installation, unlike sdkmanager --sdk_root. A symlink to the hosted
    # installation listed our pinned package correctly in sdkmanager but
    # avdmanager saw no valid images. Copy only the installed toolchain.
    shutil.copytree(host / "cmdline-tools" / "latest", sdk / "cmdline-tools" / "latest",
                    symlinks=False)
    for key, spec in verified.items():
        target = sdk if key == "emulator" else sdk / "system-images" / "android-35" / "google_apis"
        target.mkdir(parents=True, exist_ok=True)
        archive = archives / spec["url"].rsplit("/", 1)[-1]
        # unzip preserves the executable mode of the official Linux binaries.
        subprocess.run(["unzip", "-q", str(archive), "-d", str(target)], check=True)
        (target / spec["root"] / "package.xml").write_text(local_metadata(host, spec))
        archive.unlink()
    archives.rmdir()


if __name__ == "__main__":
    main()
