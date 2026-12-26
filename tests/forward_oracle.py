"""Packed and scalar floating-point producer/consumer chains, including NaN recovery."""
import argparse
from pathlib import Path
import random
import struct
import tempfile

import function_oracle
from function_oracle import DATA, compare

SEED = 50801
# The last two forms use scalar FMADD/FMSUB with an independent addend.
FORMS = ((0, 32, 2), (1 << 30, 32, 4), (0x40400000, 64, 2), (0, 32, 1), (1 << 22, 64, 1))


def subtract(form, rd, rn, rm):
    flags, _, lanes = form
    return (0x1e203800 if lanes == 1 else 0x0ea0d400) | flags | rm << 16 | rn << 5 | rd


def fused(form, negative, rd, rn, rm, acc):
    flags, _, lanes = form
    if lanes == 1:
        return 0x1f000000 | flags | negative << 15 | rm << 16 | acc << 10 | rn << 5 | rd
    return 0x0e20cc00 | flags | negative << 23 | rm << 16 | rn << 5 | acc


def flags(work):
    # Force all 16 NZCV inputs, including combinations arithmetic rarely sets.
    for nzcv in range(16):
        words = [0xad400c02]  # LDP Q2,Q3,[X0]
        for cc in range(16):
            words += [
                0xd51b4203, 0x9a8600a4 | cc << 12, 0x1e630c41 | cc << 12,
                0x54000040 | cc, 0x910004e7,
                0xf9000004 | (cc * 6 + 4) << 10, 0xfd000001 | (cc * 6 + 5) << 10,
                0xf9000007 | (cc * 6 + 6) << 10,
                0xfa510886 | cc << 12, 0xd53b4208, 0xf9000008 | (cc * 6 + 7) << 10,
                0xd51b4203, 0x1e22042c | cc << 12, 0xd53b4208, 0xf9000008 | (cc * 6 + 8) << 10,
            ]
        words.append(0xd65f03c0)
        compare(work, struct.pack(f"<{len(words)}I", *words), [DATA, 0, 0, nzcv << 28, 0, 17, 83],
                struct.pack("<4d", 2.5, 8, 9, -3) + bytes(16 * 48))
    print("PASS: all 256 NZCV and condition combinations, B.cond, CSEL, FCSEL, CCMP, FCCMP vs Unicorn")


def negative_and_sqrt(work):
    """FNMUL, FNMADD, FNMSUB and FSQRT with NaNs, aliasing and forwarded operands."""
    rng = random.Random(SEED + 2)
    cases = operations = 0
    for bits in (32, 64):
        precision = (bits == 64) << 22
        sign = 1 << (bits - 1)
        one = 0x3f800000 if bits == 32 else 0x3ff0000000000000
        inf = 0x7f800000 if bits == 32 else 0x7ff0000000000000
        nan = inf | ((sign - inf) >> 1)
        special = [0, sign, 1, sign+1, one, one-1, one+1, one|sign, inf-1, inf, inf|sign,
                   inf+9, (inf+4)|sign, nan+3, (nan+1)|sign]
        for opcode in (0x1e208800, 0x1f200000, 0x1f208000, 0x1e21c000):
            for trial in range(24):
                data = bytearray(rng.randbytes(16 * 96))
                if trial < 14:
                    for off in range(0, 512, bits // 8):
                        data[off:off + bits // 8] = rng.choice(special).to_bytes(bits // 8, "little")
                words = [0x3dc00000 | r << 10 | r for r in range(32)]
                for i in range(32):
                    r, a, b = (i+7) % 32, (i+13) % 32, (i+26) % 32
                    rn, rm, acc = [(i,a,b), (r,i,b), (r,a,i), (i,i,i), (r,r,b), (r,b,r), (b,r,r),
                                   (r,a,b)][(i+trial) % 8]
                    if trial % 3 == 1:
                        words.append(0x1e202800 | precision | b << 16 | a << 5 | r)  # fadd
                    if trial % 3 == 2:
                        words.append(0x3dc00000 | r << 10 | r)
                    word = opcode | precision | rn << 5 | i
                    if opcode != 0x1e21c000:
                        word |= rm << 16
                    if opcode >> 24 == 0x1f:
                        word |= acc << 10
                    words += [word, 0x1e208800 | precision | a << 16 | i << 5 | r,
                              0x3d800000 | (32+i) << 10 | i, 0x3d800000 | (64+i) << 10 | r]
                    operations += 2
                words.append(0xd65f03c0)
                try:
                    compare(work, struct.pack(f"<{len(words)}I", *words), [DATA], bytes(data))
                except Exception as error:
                    raise AssertionError((SEED+2, hex(opcode), bits, trial)) from error
                cases += 1
    print(f"PASS: {cases} scalar functions, {operations} FNMUL/FNMADD/FNMSUB/FSQRT vs Unicorn, seed={SEED+2}")


def integer_vectors(work):
    rng = random.Random(SEED + 1)
    cases = chains = 0
    for q in (0, 1 << 30):
        ops = [0x0e201c00 | u << 29 | size << 22 for u in range(2) for size in range(4)]
        ops += [0x0e208400 | u << 29 | size << 22 for u in range(2) for size in range(4 if q else 3)]
        for opcode in ops:
            for trial in range(8):
                shift = rng.randrange(16)
                words = [0x3dc00000 | r << 10 | r for r in range(32)]
                data = rng.randbytes(shift + 16 * 65)
                for i in range(32):
                    a, b = (i + 5) % 32, (i + 19) % 32
                    rn, rm = [(i,b), (a,i), (a,a), (i,i)][(trial + i) % 4]
                    first = (rn, rm, i, i)[(trial + i // 4) % 4]
                    if trial & 2:
                        words.append(0x4e201c00 | a << 16 | b << 5 | first)  # AND
                    else:
                        words.append(0x3dc00000 | a << 10 | first)
                    if trial & 1:
                        words.append(0xfa47182a if trial & 4 else 0xf1000442)  # CCMP or SUBS
                    words.append(opcode | q | rm << 16 | rn << 5 | i)
                    words.append(0x3d800000 | (32 + i) << 10 | i)
                    chains += 1
                words.append(0xd65f03c0)
                compare(work, struct.pack(f"<{len(words)}I", *words), [DATA + shift, 42, 4], data)
                cases += 1
    print(f"PASS: {cases} NEON functions, {chains} integer forwarding chains vs Unicorn, seed={SEED + 1}")


def run(work):
    rng = random.Random(SEED)
    cases = chains = 0
    for current in FORMS:
        _, bits, _ = current
        sign = 1 << (bits - 1)
        one = 0x3f800000 if bits == 32 else 0x3ff0000000000000
        inf = 0x7f800000 if bits == 32 else 0x7ff0000000000000
        edge = [0, sign, one, sign | one, one + 1, one - 1, 1, sign | 1, inf - 1, inf, sign | inf,
                inf | 13, sign | inf | ((sign - inf) >> 1) | 17]
        for previous in FORMS:
            for negative in (0, 1):
                for trial in range(8):
                    shift = rng.randrange(16)
                    # Keep all source and destination bytes visible to Unicorn.
                    data = bytearray(rng.randbytes(shift + 16 * 65 + 7))
                    if trial < 4:
                        for offset in range(shift, shift + 16 * 32, bits // 8):
                            data[offset:offset + bits // 8] = rng.choice(edge).to_bytes(bits // 8, "little")
                    words = [0x3dc00000 | r << 10 | r for r in range(32)]
                    for i in range(32):
                        r, a, b = (i + 13) % 32, (i + 4) % 32, (i + 29) % 32
                        rn, rm, acc = [(r,a,b), (a,r,b), (a,b,r), (r,r,r), (r,b,r), (b,r,r),
                                       (r,r,b), (b,b,r)][(i + trial) % 8]
                        if trial % 4 == 0:
                            # The second register of an LDP lives in XMM0.
                            words.append(0xad400000 | ((i % 16) * 2) << 15 | r << 10 | a)
                        else:
                            words.append(subtract(previous, r, b, a))
                        dest = i if current[2] == 1 else acc
                        words.append(fused(current, negative, i, rn, rm, acc))
                        if trial & 1:
                            words.append(subtract(previous, r, dest, a))
                            dest = r
                        words.append(0x3d800000 | (32 + i) << 10 | dest)
                        chains += 1
                    words.append(0xd65f03c0)
                    try:
                        compare(work, struct.pack(f"<{len(words)}I", *words), [DATA + shift], bytes(data))
                    except Exception as error:
                        raise AssertionError((SEED, previous, current, negative, trial, shift)) from error
                    cases += 1
    print(f"PASS: {cases} FP functions, {chains} forwarding chains vs Unicorn, seed={SEED}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=Path)
    args = parser.parse_args()
    if args.runner:
        function_oracle.RUNNER = args.runner.resolve(strict=True)
    with tempfile.TemporaryDirectory() as tmp:
        negative_and_sqrt(Path(tmp))
        flags(Path(tmp))
        integer_vectors(Path(tmp))
        run(Path(tmp))
