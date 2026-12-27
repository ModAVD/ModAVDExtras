"""Check the candidate, never execute a downloaded binary. SPDX-License-Identifier: LGPL-3.0-or-later"""
import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from urllib.request import Request, urlopen

REPO = "ModAVD/ModAVDExtras"
SHIM = {"nemu_connect", "nemu_disconnect", "nemu_get_display_id", "nemu_capture_display"}

CC = "clang" if sys.platform == "win32" else "cc"

def get(url):
    headers = {"User-Agent": "extras-abi-ci"}
    # Without a token the runners share one small allowance of API calls.
    if url.startswith("https://api.github.com/") and os.environ.get("GH_TOKEN"):
        headers["Authorization"] = "Bearer " + os.environ["GH_TOKEN"]
    with urlopen(Request(url, headers=headers), timeout=30) as r:
        return r.read()

def run(*cmd):
    return subprocess.check_output(cmd, text=True)

def symbols(path):
    if sys.platform == "win32":
        return set(re.findall(r"^\s*Name: (\S+)\s*$", run("llvm-readobj", "--coff-exports", path), re.M))
    if sys.platform == "darwin":
        return set(run("nm", "-gjU", path).split())
    return {line.split()[-1] for line in run("nm", "-D", "--defined-only", path).splitlines() if line.strip()}

def layouts(source):
    text = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    values = {n: n for n in re.findall(r"^\s*(MODAVD_\w+)\s*=", text, re.M)}
    structs = re.findall(r"typedef\s+struct\s+(\w+)\s*\{([^}]+)\}\s*(\w+);", text, re.S)
    if not values or not structs:
        raise ValueError("could not enumerate published header")
    for tag, fields, name in structs:
        if tag != name:
            raise ValueError("unsupported typedef " + name)
        values["sizeof " + name] = "sizeof(" + name + ")"
        values["alignof " + name] = "_Alignof(" + name + ")"
        for field in filter(str.strip, fields.split(";")):
            match = re.search(r"\b(\w+)\s*$", field)
            if not match:
                raise ValueError("unsupported field " + field)
            member = match[1]
            values[f"offsetof {name}.{member}"] = f"offsetof({name}, {member})"
            values[f"sizeof {name}.{member}"] = f"sizeof((({name}*)0)->{member})"
    return values

def native_probe(base, inc, expressions, name):
    statements = [f'printf("{k}=%lld\\n", (long long)({v}));' for k,v in sorted(expressions.items())]
    src = base / (name + ".c")
    src.write_text('#include "modavd_extras.h"\n#include <stdio.h>\nint main(void){\n' +
                   "\n".join(statements) + "\nreturn 0;}\n", encoding="utf-8")
    out = base / (name + ".exe")
    run(CC, "-std=c11", "-Werror", "-I", inc, src, "-o", out)
    return run(out).splitlines()

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("build", type=Path)
    opt = parser.parse_args()
    stable = [r for r in json.loads(get("https://api.github.com/repos/" + REPO + "/releases?per_page=100"))
              if not r["draft"] and not r["prerelease"] and re.fullmatch(r"v\d+\.\d+\.\d+", r["tag_name"])]
    stable.sort(key=lambda r: [int(n) for n in r["tag_name"][1:].split(".")], reverse=True)
    if not stable:
        raise SystemExit("no stable release")
    names = (["modavd_extras.dll", "external_renderer_ipc.dll"] if sys.platform=="win32" else
             ["libmodavd_extras.dylib" if sys.platform=="darwin" else "libmodavd_extras.so"])
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)
        for name in names:
            # A release may lack the macOS library, and only that: take the newest one that has it.
            releases = stable if sys.platform == "darwin" else stable[:1]
            tag, a = next(((r["tag_name"], a) for r in releases for a in r["assets"] if a["name"] == name), (None, None))
            if not a:
                checked = ", ".join(r["tag_name"] for r in releases)
                raise SystemExit(f"no release has {name}; checked release tags: {checked}")
            payload = get(f"https://github.com/{REPO}/releases/download/{tag}/{name}")
            if a["digest"] != "sha256:" + hashlib.sha256(payload).hexdigest() or len(payload) != a["size"]:
                raise SystemExit("official release digest/size mismatch: " + name)
            prior = base / name
            prior.write_bytes(payload)
            old, new = symbols(prior), symbols(opt.build / name)
            if not old or old - new or (name == "external_renderer_ipc.dll" and new != SHIM):
                raise SystemExit(f"exports differ: {name}, missing={old-new}, shim-extra={new-SHIM if name.startswith('external') else set()}")
            print(f"{tag} {name}: {len(old)} published exports retained ({len(new)} current)")
        tag = stable[0]["tag_name"]
        header = get(f"https://raw.githubusercontent.com/{REPO}/{tag}/include/modavd_extras.h").decode()
        (base / "modavd_extras.h").write_text(header, encoding="utf-8")
        values = layouts(header)
        old = native_probe(base, base, values, "old")
        # A quoted include would look beside the probe source first. Keep
        # the candidate probe in a different directory from the old header.
        fresh = base / "fresh"
        fresh.mkdir()
        new = native_probe(fresh, Path("include").resolve(), values, "candidate")
        if old != new:
            raise SystemExit("layout/constants differ: " + repr(set(old)^set(new)))
        print(f"{len(old)} layout/constant observations of {tag} matched")
        if sys.platform != "linux":
            return
        client = base / "legacy"
        build = opt.build.resolve()
        run("cc", "-std=c11", "-Werror", "-I", base, "tests/release_client.c", "-L", build,
            "-lmodavd_extras", "-Wl,-rpath," + str(build), "-o", client)
        # A synthetic, previously published 2x1 BGRA shared frame. O_EXCL:
        # never replace or remove a region unless this run created it.
        region = Path("/dev/shm/videmulator65138")
        with region.open("xb") as f:
            try:
                f.write(struct.pack("<4IQ8B", 2,1,60,7,1234567, 1,2,3,4, 17,33,65,129))
                f.flush()
                print(run(client), end="")
            finally:
                region.unlink()

if __name__ == "__main__":
    main()
