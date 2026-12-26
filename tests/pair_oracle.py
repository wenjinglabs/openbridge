"""Two adjacent FP operations. Observe both results and the cumulative flags on ARM64."""
import argparse
from pathlib import Path
import random
import struct
import tempfile

import function_oracle as oracle
from forward_oracle import FORMS
from fpsr_oracle import RET

SEED = 51101
SCALAR = (0x1e200800, 0x1e201800, 0x1e202800, 0x1e203800, 0x1e208800, 0x1e21c000,
          0x1f000000, 0x1f008000, 0x1f200000, 0x1f208000)
PACKED = (0x2e20dc00, 0x2e20fc00, 0x0e20d400, 0x0ea0d400, 0x0e20cc00, 0x0ea0cc00)


def generate():
    rng = random.Random(SEED)
    for flags, bits, lanes in FORMS:
        sign = 1 << (bits-1)
        inf = 0x7f800000 if bits == 32 else 0x7ff0000000000000
        one = 0x3f800000 if bits == 32 else 0x3ff0000000000000
        tiny = sign - inf
        edge = [0, 1, 2, tiny-1, tiny, tiny+1, one-1, one, one+1, inf-1, inf, inf+3, inf+tiny//2+7]
        scalar = lanes == 1
        ops = SCALAR if scalar else PACKED
        for start in ((2, 3, 5) if scalar else (2, 3)):
            for stop in range(len(ops)):
                for trial in range(256):
                    r = (trial // 4) % 4
                    a, b, c = (r+1)%4, (r+2)%4, (r+3)%4
                    first = ops[start] | flags | r | (0 if start == 5 else 1 << 16)
                    rn, rm, acc = [(r, a, b), (b, r, a), (a, b, r), (r, r, r),
                                   (r, a, r), (a, r, r), (r, r, a), (b, c, a)][(trial//16)%8]
                    rd = trial % 4
                    if scalar and stop == 5:
                        rn = r
                    second = ops[stop] | flags | rn << 5
                    if not scalar or stop != 5:
                        second |= rm << 16
                    if scalar and stop >= 6:
                        second |= acc << 10
                    second |= acc if not scalar and stop >= 4 else rd
                    data = bytearray()
                    for reg in range(4):
                        for lane in range(128//bits):
                            if lane >= lanes:
                                value = inf + 7  # unused high-lane signaling NaN
                            elif trial < 128:
                                value = rng.choice(edge) | rng.choice((0, sign))
                            else:
                                value = rng.getrandbits(bits)
                            data.extend(value.to_bytes(bits//8, "little"))
                    yield first, second, bytes(data)


def compare(work, cases):
    code, data = [], bytearray()
    for i, (first, second, raw) in enumerate(cases):
        # Reload all operands, including all potential output aliases.
        code += [0x3dc00000 | (5*i + r) << 10 | r for r in range(4)]
        code += [0xd51b4421 if i & 1 else 0xd51b443f, first, second, 0xd53b4422,
                 0xf9000002 | ((10*i+8) << 10)]
        code += [0x3d800000 | (5*i + r) << 10 | r for r in range(4)]
        data.extend(raw + bytes(16))
    code.append(RET)
    image = struct.pack(f"<{len(code)}I", *code)
    expected, result = oracle.observe(work, image, [oracle.DATA, 0x08000080], bytes(data))
    for key, value in expected.items():
        if result[key] != value:
            for i, (first, second, raw) in enumerate(cases):
                part = slice(i*160, (i+1)*160)
                a, b = [r["data_hex"][part] for r in (expected, result)]
                if a != b:
                    raise AssertionError(f"{first:08x} {second:08x} input {raw.hex()} ARM {a} bridge {b}")
            raise AssertionError(key)


def run(work):
    cases = list(generate())
    for i in range(0, len(cases), 64):
        compare(work, cases[i:i+64])
    print(f"PASS: {len(cases)} FP pairs, both destinations and FPSR vs Unicorn, seed={SEED}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=Path)
    options = parser.parse_args()
    if options.runner:
        oracle.RUNNER = options.runner.resolve(strict=True)
    with tempfile.TemporaryDirectory() as temp:
        run(Path(temp))
