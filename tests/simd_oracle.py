"""Differential test for integer Advanced SIMD. Preserve every intermediate result."""
import argparse
import random
import struct
import tempfile
from pathlib import Path

import function_oracle
from function_oracle import compare, DATA

SEED = 50202


def encodings(rng):
    for q in (0, 1 << 30):
        for offset in range(16 if q else 8):
            yield "ext", 0x2e010000 | q | offset << 11, 0
        for wide in (0, 1 << 29):
            base = 0x0e000000 | q | wide
            for mode in range(16):
                if mode == 15 and wide and not q:
                    continue
                for x in (0, 1, 127, 128, 170, 255, rng.getrandbits(8)):
                    yield "constant", (0x01000400 | base | mode << 12 | (x >> 5) << 16 | (x & 31) << 5), 0
            for size in range(3):
                arith = base | size << 22 | 1 << 16
                for op in (0x200000, 0x201000, 0x202000, 0x203000, 0x206400, 0x206c00,
                           0x208000, 0x209400, 0x20a000, 0x20c000):
                    yield "arithmetic", arith | op, 0
                yield "pair-long", base | size << 22 | 0x202800, 0
                yield "pair-long-acc", base | size << 22 | 0x206800, 0
                yield "sat-narrow", base | size << 22 | 0x214800, 3
                if wide:
                    yield "sat-narrow-unsigned", base | size << 22 | 0x212800, 3
                if not wide:
                    yield "multiply", arith | 0x209c00, 0
                    yield "narrow", arith | 0x202800, 0
            for size in range(3 + bool(q)):
                yield "sat-add", base | size << 22 | 0x210c00, 3
                yield "sat-sub", base | size << 22 | 0x212c00, 3
                if not wide:
                    yield "pair-add", base | size << 22 | 0x21bc00, 0
                yield "variable-shift", base | size << 22 | 0x214400, 0
                bits = 8 << size
                for shift in range(bits):
                    right = base | 0x01000400 | ((2 * bits - shift - 1) << 16)
                    yield "shift", right, 0
                    yield "accumulate", right | 0x1000, 0
                    left = base | 0x01000400 | ((bits + shift) << 16)
                    if not wide:
                        yield "shift-left", left | 0x5000, 0
                    if size < 3:
                        yield "shift-long", left | 0xa000, 0
        for size in range(4):
            for index in range(16 >> size):
                lane = 0x0e000000 | q | ((2 * index + 1) << (size + 16))
                if q or size < 3:
                    yield "dup", lane | 0x400, 0
                if bool(q) == (size == 3):
                    yield "umov", lane | 0x3c00, 1
                if size < (3 if q else 2):
                    yield "smov", lane | 0x2c00, 1
                if q:
                    yield "ins", lane | 0x1c00, 2
                    for src in range(16 >> size):
                        yield "copy", lane | 0x20000400 | (src << (size + 11)), 0
    yield "pair-sum", 0x5ef1b800, 0


def register_banks(work):
    # Every destination, every source, both 64-bit halves, exact aliases and
    # cross-bank aliases. X0 deliberately misaligns guest Q loads and stores.
    operations = (
        0x0e200000, 0x6ea02000, 0x6e601000, 0x4ea08000, 0x2e20a000, 0x6e20c000,  # widening
        0x0ea09c00, 0x4e609400, 0x6ea09400, 0x0ea0c000,  # mul, mla, mls, smull
        0x0e206c00, 0x4ea06400, 0x6e606c00, 0x6ea06400,  # signed / unsigned min and max
        0x4e201c00, 0x0e601c00, 0x6ee01c00, 0x6e601c00, 0x2ea01c00, 0x0ea01c00,
        0x4ee01c00, 0x6e201c00, 0x6ee08400, 0x4ea04400,  # logic, sub, variable shift
        0x4e20cc00, 0x4ee0cc00, 0x1f400000, 0x1f008000, 0x4e20d400, 0x4ee0d400,  # FP
    )
    rng = random.Random(SEED + 1)
    cases = 0
    for trial, (a, b) in enumerate(((0, 0), (1, 0), (0, 16), (8, 8), (15, 17), (31, 9))):
        for opcode in operations:
            # Load different bit patterns into all 32 registers once, then
            # check the entire dependency chain, including helper calls.
            offset = (trial * 3 + 1) % 16
            data = rng.randbytes(offset + 32 * 16) + bytes(32 * 16) + b"guard"
            words = [0x3dc00000 | i << 10 | i for i in range(32)]
            for rd in range(32):
                rn, rm, ra = (rd + a) % 32, (rd + b) % 32, (rd + a + b) % 32
                word = opcode | rm << 16 | rn << 5 | rd
                if opcode >> 24 == 0x1f:
                    word |= ra << 10
                words += [word, 0x3d800000 | (32 + rd) << 10 | rd]
            words.append(0xd65f03c0)
            try:
                compare(work, struct.pack(f"<{len(words)}I", *words), [DATA + offset], data)
            except Exception as exc:
                raise AssertionError((trial, hex(opcode), offset, SEED + 1)) from exc
            cases += 1
    print(f"PASS: {cases} functions, {cases * 32} results across V0..V31 vs Unicorn, seed={SEED + 1}")


def test(work):
    rng = random.Random(SEED)
    corpus = list(encodings(rng))
    cases = count = 0
    for trial in range(6):
        rng.shuffle(corpus)
        for chunk in range(0, len(corpus), 12):
            words, log = [], []
            data = bytearray()
            args = [DATA, rng.getrandbits(64)]
            for i, (name, word, mode) in enumerate(corpus[chunk:chunk + 12]):
                # Three 16-byte inputs, one result, all in a disjoint 64-byte slot.
                data += (bytes([0, 255, 128, 127, 0, 128, 255, 127]) * 6 if trial == 0 else rng.randbytes(48))
                data += bytes(16)
                for reg in range(3):
                    words.append(0x3dc00000 | ((4 * i + reg) << 10) | reg)
                rd = [2, 0, 1, 2, 1, 0][trial]
                if mode == 1:
                    rd = 31 if trial == 4 else 3
                elif mode == 2:
                    word |= (31 if trial == 4 else 1) << 5
                word |= rd
                log.append((name, hex(word)))
                if mode == 3:
                    words.append(0xd51b443f)  # msr fpsr,xzr
                words.append(word)
                if mode == 3:
                    # Overwrite a consumed input word with the entire FPSR.
                    words += [0xd53b4424, 0xf9000004 | (8 * i << 10)]
                if mode == 1:
                    words.append(0xf9000000 | ((8 * i + 6) << 10) | rd)
                else:
                    words.append(0x3d800000 | ((4 * i + 3) << 10) | rd)
                count += 1
            words.append(0xd65f03c0)
            try:
                compare(work, struct.pack(f"<{len(words)}I", *words), args, bytes(data))
            except Exception as exc:
                raise AssertionError((trial, chunk, log, SEED)) from exc
            cases += 1
    print(f"PASS: {cases} functions, {count} SIMD results vs Unicorn including lane aliases, seed={SEED}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, help="alternate ob-func for testing fallback builds")
    args = parser.parse_args()
    if args.runner:
        function_oracle.RUNNER = args.runner.resolve(strict=True)
    with tempfile.TemporaryDirectory() as tmp:
        register_banks(Path(tmp))
        test(Path(tmp))
