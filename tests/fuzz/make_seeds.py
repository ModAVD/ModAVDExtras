"""Write the starting inputs of the fuzz targets: make_seeds.py <folder>. SPDX-License-Identifier: LGPL-3.0-or-later"""
import struct
import sys
from pathlib import Path

SEQ = 0x80000000
EXACT_SIMD = 32 | 4


def frame(width, height, fmt=2, flags=EXACT_SIMD, region=None, fps=60, number=7, ts=123456789):
    if region is None:
        region = min(24 + width * height * 4, 65535)
    return (struct.pack("<BBHHH", fmt, flags, region, 4096, 0) + struct.pack("<4IQ", width, height, fps, number, ts) +
            bytes(range(1, 252)))


def console(ops, answers, text=b"ab", step=0):
    """answers: the greeting, then one for every line the library sends"""
    return bytes([0, step, len(text), *ops]) + text + b"\xff".join(answers)


GREETING = b"Android Console: Authentication required\r\nOK\r\n"
KEY = b"KO: usage: event key <code> <0|1>\r\n"
IME = b"connected=1\r\nversion=1\r\ntextmode=0\r\nactive=1\r\nOK\r\n"
OK = b"OK\r\n"

SEEDS = {
    "frame": [
        frame(17, 5), frame(33, 3, fmt=1), frame(48, 7, fmt=3, flags=EXACT_SIMD | 1), frame(16, 16, flags=8),
        frame(19, 4, fps=SEQ | 60, number=8), frame(19, 4, fps=SEQ | 60, number=9), frame(8, 8, ts=0),
        frame(8, 8, ts=0, flags=EXACT_SIMD | 2), frame(64, 64, region=100), frame(4, 4, region=10),
        # width * height * 4 is a multiple of 2**64
        frame(0x80000000, 0x80000000, fmt=1, region=4096), frame(0x20000000, 0x20000000, fmt=1, region=4096),
    ],
    "text": [
        b"emulator-5554", b"127.0.0.1:20011", b"host:65536", b"hello you\tand\\me\n", "中文 é 🌱\n".encode(),
        "中".encode() * 200, b"x" * 479 + "中!".encode(), b"\x80" * 600, b"a" + b"\xbf" * 1000 + b"\n",
    ],
    "console": [
        console((0, 9, 4, 6), [GREETING, OK, KEY] + [OK] * 6),
        console((3, 2, 3, 7), [GREETING, OK, IME, OK, IME, OK, IME] + [OK] * 6, step=3),
        console((3, 0, 0, 0), [GREETING, OK, b"active=0\r\nOK\r\n", b"KO: refused\r\n", KEY]),
        console((4, 5, 12, 0), [GREETING, OK, OK, OK, b"KO usage: x\r\n", b"OK: done\r\n"]),
        console((0, 9, 3, 4), [GREETING, b"KO: bad token\r\n"] * 4),
        console((0, 0, 0, 0), [b"KO: go away\r\n"]), console((1, 1, 1, 1), [b"x" * 5000]), console((0, 3, 4, 1), []),
    ],
}

for name, inputs in SEEDS.items():
    folder = Path(sys.argv[1]) / name
    folder.mkdir(parents=True, exist_ok=True)
    for i, data in enumerate(inputs):
        (folder / f"seed-{i:02}").write_bytes(data)
