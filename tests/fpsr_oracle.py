"""Check guest-visible FPSR at instruction boundaries against a separate ARM64 implementation."""
import argparse
from pathlib import Path
import random
import struct
import tempfile

import function_oracle as oracle

SEED = 41341
RET = 0xd65f03c0


def generate():
    rng = random.Random(SEED)
    for label, bits, lanes, layout in (("s", 32, 1, 0), ("d", 64, 1, 0x400000),
                                      ("2s", 32, 2, 0), ("4s", 32, 4, 0x40000000),
                                      ("2d", 64, 2, 0x40400000)):
        sign = 1 << (bits - 1)
        inf = 0x7f800000 if bits == 32 else 0x7ff0000000000000
        tiny = sign - inf
        one = inf // 2 - tiny // 2
        snan, qnan = inf + 17, inf + (tiny >> 1) + 21
        if lanes == 1:
            # Rd=2, Rn=0, Rm=1 and Ra=2 for fused operations.
            codes = [0x1e210802, 0x1e211802, 0x1e212802, 0x1e213802, 0x1e218802, 0x1e21c002,
                     0x1f010802, 0x1f018802, 0x1f210802, 0x1f218802, 0x1e22c002,
                     0x1e212000, 0x1e212010, 0x1e202008, 0x1e202018, 0x1e21e40a,
                     0x1e21e41a, 0x1e21041a, 0x1e20c002, 0x1e214002, 0x1e220c01]
            if bits == 64:
                codes[10] = 0x1e224002
        else:
            codes = [0x0e21d402, 0x0ea1d402, 0x2e21dc02, 0x2e21fc02, 0x0e21cc02, 0x0ea1cc02]
        edges = [(0, 0, 0), (0, inf, qnan), (inf, 0, snan), (inf, one, sign | inf),
                 (snan, qnan, snan), (qnan, snan, qnan), (qnan, one, qnan), (one, qnan, 0),
                 (one + 1, one - 2, sign | one), (one, 0, 0), (one, sign, inf),
                 (tiny, one - 1, 0), (tiny, one + 1, 0), (1, one, 1), (1, 2, tiny),
                 (inf-1, inf-1, sign | one), (1, inf-1, tiny-1), (one, one, 0)]
        if bits == 64:
            edges.extend((value, 0, 0) for value in (0x380fffffe0000000, 0x380fffffe0000001,
                                                    0x380fffffffffffff, 0x47effffff0000000))
        for word in codes:
            for i in range(320):
                triples = []
                for k in range(128 // bits):
                    if k >= lanes:
                        # Signaling NaNs and 0/0 in unused upper lanes must never set IOC.
                        t = (snan, 0, 1) if i % 2 else (0, 0, 0)
                    elif i < len(edges) * 2:
                        t = edges[(i + k) % len(edges)]
                    else:
                        t = tuple(rng.getrandbits(bits) for _ in range(3))
                    triples.append(t)
                buf = b"".join(v.to_bytes(bits // 8, "little") for reg in zip(*triples) for v in reg)
                yield label, word | layout, buf


def batch(work, cases):
    data, code = bytearray(), []
    for i, (_, word, raw) in enumerate(cases):
        data.extend(raw + bytes(16))
        # Alternate explicit clears with seed bits (QC, IDC) and accumulated state.
        code.extend([0x3dc00000 | ((4*i + reg) << 10) | reg for reg in range(3)])
        if i % 4 != 3:
            code.append(0xd51b4421 if i % 4 == 2 else 0xd51b443f)
        code += [word, 0xd53b4422, 0xf9000002 | ((i*8 + 6) << 10),
                 0x3d800002 | ((4*i + 2) << 10)]
    code.append(RET)
    image = struct.pack(f"<{len(code)}I", *code)
    try:
        expected, actual = oracle.observe(work, image, [oracle.DATA, 0x08000080], bytes(data))
    except RuntimeError:
        if len(cases) == 1:
            raise AssertionError(f"JIT or decode mismatch {cases[0]}")
        for case in cases:
            batch(work, [case])
        raise
    for i, (label, word, raw) in enumerate(cases):
        part = slice(i*128+64, (i+1)*128)
        a, b = (record["data_hex"][part] for record in (expected, actual))
        if a != b:
            raise AssertionError(f"{label} {word:08x} input={raw.hex()} expected={a} bridge={b}")
    for key, value in expected.items():
        if actual[key] != value:
            raise AssertionError(key)
    if actual["fpsr"] != actual["x"][2]:
        raise AssertionError("lost FPSR at return")


def run(work):
    records = list(generate())
    for first in range(0, len(records), 96):
        batch(work, records[first:first+96])
    print(f"PASS: {len(records)} scalar and vector results, FPSR snapshots, accumulation and clears vs Unicorn, seed={SEED}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=Path)
    options = parser.parse_args()
    if options.runner:
        oracle.RUNNER = options.runner.resolve(strict=True)
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
