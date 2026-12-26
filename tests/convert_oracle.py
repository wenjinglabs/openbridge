"""Scalar AArch64 integer/fixed-point conversions vs Unicorn, including FPSR."""
import argparse
from pathlib import Path
import random
import struct
import subprocess
import tempfile

import function_oracle as oracle

SEED = 41101
RET = 0xd65f03c0


def forms():
    rng = random.Random(SEED)
    for wide in (False, True):
        fmt, top = ("d", 64) if wide else ("f", 32)
        fp = [int.from_bytes(struct.pack("<" + fmt, v), "little") for v in
              (0., -0., .125, -.125, .5, -.5, 1.5, -1.5, 2.5, -2.5, 1., -1., 2.**31, -2.**31,
               2.**32, 2.**63, -2.**63, 2.**64, 2.**-64, 2.**-33, 2.**-32, -2.**-64, float("inf"),
               -float("inf"), float("nan"))]
        fp += [1, (1 << (top-1)) | 1, fp[-3]+7, fp[-2]-1, fp[-3]-1, fp[14]-1, fp[17]-1]
        for sf in (0, 1):
            bits = 32 << sf
            integers = [0, 1, (1 << bits)-1, 1 << (bits-1), (1 << (bits-1))-1, (1 << (bits-1))+1]
            for shift in (24, 25, 53, 54, bits-1):
                integers.extend((1 << shift) + adj for adj in (-3, -1, 1, 3))
            for unsigned in (0, 1):
                flags = sf << 31 | int(wide) << 22 | unsigned << 16
                for fixed in range(bits+1):
                    scale = ((64-fixed) & 63) << 10
                    into_fp = (0x1e020000 | scale if fixed else 0x1e220000) | flags
                    for value in integers + [rng.getrandbits(64) for _ in range(6)]:
                        yield True, into_fp, value
                    reverse = [0x1e180000 | scale] if fixed else [
                        0x1e200000, 0x1e280000, 0x1e300000, 0x1e380000, 0x1e240000]
                    for base in reverse:
                        for value in fp + [rng.getrandbits(top) for _ in range(4)]:
                            yield False, base | flags, value


def batch(tmp, records):
    words = []
    data = bytearray()
    for to_float, code, value in records:
        offset = len(data)
        data.extend(struct.pack("<Q", value) + b"\xff" * 24)
        words += [0xd51b443f,                                  # msr fpsr,xzr
                  0xf9400001 | (offset // 8) << 10,            # ldr x1,[x0,...]
                  0x3dc0001f | (offset // 16) << 10]           # ldr q31,[x0,...]
        if to_float:
            words += [code | (1 << 5) | 31, 0x3d80001f | (offset // 16) << 10]  # overwrite V31
        else:
            words += [code | (31 << 5) | 1, 0xf9000001 | (offset // 8) << 10]   # overwrite X1
        words += [0xd53b4424, 0xf9000004 | ((offset+16)//8) << 10]  # mrs x4,fpsr; str x4
    words.append(RET)
    image = struct.pack(f"<{len(words)}I", *words)
    expected, actual = oracle.observe(tmp, image, [oracle.DATA], bytes(data))
    a, b = expected["data_hex"], actual["data_hex"]
    for i, record in enumerate(records):
        part = slice(i*64, i*64+64)
        if a[part] != b[part]:
            raise AssertionError(f"op={record[1]:08x} input={record[2]:016x} oracle={a[part]} bridge={b[part]}")
    for key, value in expected.items():
        if value != actual[key]:
            raise AssertionError(key)


def run(tmp):
    cases = list(forms())
    for start in range(0, len(cases), 128):
        batch(tmp, cases[start:start+128])
    for code in (0x1e020000, 0x1e03_7c00, 0x1e18_0000, 0x1e19_7c00, 0x1ea2_0000, 0x1e02_0800):
        file = tmp / "invalid.bin"
        file.write_bytes(struct.pack("<II", code, RET))
        proc = subprocess.run([oracle.RUNNER, file], capture_output=True)
        if not proc.returncode or b'"stage":"decode"' not in proc.stderr:
            raise AssertionError(f"invalid conversion accepted {code:08x}")
    print(f"PASS: {len(cases)} integer/fixed-point conversions and FPSR vs Unicorn, 6 invalid encodings, seed={SEED}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=Path)
    args = parser.parse_args()
    if args.runner:
        oracle.RUNNER = args.runner.resolve(strict=True)
    with tempfile.TemporaryDirectory() as d:
        run(Path(d))
