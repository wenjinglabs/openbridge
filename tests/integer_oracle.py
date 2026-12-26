"""AArch64 integer differential testing with all bitfield immediates and both widths."""
import json
from pathlib import Path
import random
import struct
import tempfile

from function_oracle import BUILD, DATA, compare

SEED = 0x264170
RET = 0xD65F03C0
MASK = 2**64-1


def encode(words):
    return struct.pack(f"<{len(words)+1}I", *words, RET)


def integer_cases(rng):
    for width in (32, 64):
        wide = int(width == 64)
        sf = wide << 31
        n = wide << 22
        # Every legal SBFM, BFM and UBFM pair. Each destination still contains
        # an independently seeded value when tested for bitfield insertion.
        for op in range(3):
            words = []
            for r in range(width):
                for s in range(width):
                    base = sf | n | (op << 29) | 0x13000000
                    words.append(base | (r << 16) | (s << 10) | (len(words) + 1))
                    if len(words) == 29 or (r == width-1 and s == width-1):
                        yield "bitfield", words, [rng.getrandbits(64) for _ in range(30)], b""
                        words = []
        for shift in range(width):
            base = sf | n | 0x13800000 | (shift << 10)
            words = [base | (1 << 16) | 2, base | (31 << 16) | 3,
                     base | (1 << 16) | (31 << 5) | 4, base]
            yield "extract", words, [rng.getrandbits(64), rng.getrandbits(64)], b""

        values = [0, 1, 2, width-1, width, width+1, 2**(width-1), 2**(width-1)-1,
                  (1 << width)-1, MASK, 0x8070605040302010, 0xFFFFFFFF00000000]
        inputs = [(x, y) for x in values for y in values]
        inputs += [(rng.getrandbits(64), rng.getrandbits(64)) for _ in range(64)]
        for i, (a, b) in enumerate(inputs):
            words = [sf | 0x1ac12000 | (mode << 10) | (mode + 2) for mode in range(4)]
            for mode in range(6):
                if mode == 3 and not wide:
                    continue
                words.append(sf | 0x5ac00000 | (mode << 10) | (mode + 6))
            words.extend([sf | 0x1ac1080c, sf | 0x1ac10c0d, sf | 0x1adf0c0e, sf | 0x1ac1081f])
            for sub in range(2):
                words.append(sf | 0x1b010000 | (sub << 15) | (29 << 10) | (15 + sub))
                words.append(sf | 0x1b010000 | (sub << 15) | (31 << 10) | (17 + sub))
            if wide:
                for unsigned in range(2):
                    for sub in range(2):
                        words.append(0x9b210000 | (unsigned << 23) | (sub << 15) |
                                     (29 << 10) | (19 + 2*unsigned + sub))
                    words.append(0x9b417c00 | (unsigned << 23) | (23 + unsigned))
            # A final in-place result catches ordering bugs when reading Rn/Rm/Ra.
            words.append(sf | 0x1b010000 | ((i & 1) << 15) | ((i & 1) << 10) | (i & 1))
            yield "integer", words, [a, b] + [0]*27 + [rng.getrandbits(64)], b""


def arithmetic(rng):
    for width in (32, 64):
        sf = (width == 64) << 31
        sign = 1 << (width-1)
        boundary = [0, 1, sign-1, sign, sign+1, 2*sign-1, MASK]
        for sub in (0, 1):
            for a in boundary:
                for b in boundary:
                    for carry in (0, 1):
                        # CMP ZR, ZR sets C. ADDS ZR, ZR, ZR clears it.
                        initial = 0xeb1f03ff if carry else 0xab1f03ff
                        op = sf | 0x1a010000 | (sub << 30)
                        yield "carry", [initial, op | 2, op | (1 << 29) | 3], [a, b], b""
            for shift in (0, 1, width//2, width-1):
                for mode in range(3):
                    for flags in range(2):
                        word = sf | 0x0b010000 | (sub << 30) | (mode << 22) | (shift << 10) | (flags << 29)
                        args = [rng.getrandbits(64), rng.getrandbits(64)]
                        yield "shifted-add", [word | 31, word | 3, word | (31 << 5) | 4], args, b""
            for flags in range(2):
                for extension in range(8):
                    for shift in (0, 4):
                        word = sf | 0x0b210000 | (sub << 30) | (extension << 13) | (shift << 10) | (flags << 29)
                        yield "extended-add", [word | 5, word | (31 << 5) | 6], [rng.getrandbits(64), MASK], b""
            for immediate in (0, 1):
                for condition in range(16):
                    for a, b in [(0, 0), (1, 3), (sign, 1), (MASK, MASK)]:
                        source = 31 if immediate else 1
                        word = sf | 0x3a400000 | (sub << 30) | (source << 16) | (condition << 12)
                        word |= (immediate << 11) | (condition ^ 6)
                        yield "conditional-compare", [sf | 0x6b01001f, word], [a, b], b""
        for immediate in (0, 0xfff, 0x800):
            for flags in range(2):
                for sub in range(2):
                    word = sf | 0x11000000 | (flags << 29) | (sub << 30) | (immediate << 10)
                    yield "sp", [word | (31 << 5) | 1, word | 31], [sign], b""


def signed_memory(rng):
    for size, dest_w in [(0,0), (0,1), (1,0), (1,1), (2,0)]:
        for fill in (0x80, 0x7f, 0xff, None):
            data = rng.randbytes(256) if fill is None else bytes([fill])*256
            base = (size << 30) | 0x38800000 | (dest_w << 22)
            words = [base | (1 << 24) | (3 << 10) | 2, base | (0x1fb << 12) | 3]
            for extend in (2, 3, 6, 7):
                for scaled in (0, 1):
                    word = base | (1 << 21) | (1 << 16) | (extend << 13) | (scaled << 12) | 0x800
                    words.append(word | (len(words) + 2))
            words += [base | (7 << 12) | 0xc00 | 12, base | (3 << 12) | 0x400 | 13]
            yield "signed-memory", words, [DATA + 96, 3], data
            for extend in (6, 7):
                word = base | (1 << 21) | (1 << 16) | (extend << 13) | 0x1802
                yield "signed-index", [word], [DATA + 96, MASK], data
    for mode in (1, 2, 3):
        for offset in (-7, 0, 3):
            word = 0x68400000 | (mode << 23) | ((offset & 127) << 15) | (2 << 10) | 1
            yield "ldpsw", [word], [DATA + 64], rng.randbytes(128)


def cases(rng):
    yield from integer_cases(rng)
    yield from arithmetic(rng)
    yield from signed_memory(rng)


if __name__ == "__main__":
    counts = {}
    total = 0
    with tempfile.TemporaryDirectory() as temp:
        for index, (name, words, args, data) in enumerate(cases(random.Random(SEED)), 1):
            code = encode(words)
            try:
                compare(Path(temp), code, args, data)
            except Exception:
                dest = BUILD / "failed-integer.json"
                dest.write_text(json.dumps(dict(seed=SEED, index=index, name=name, code=code.hex(),
                                                args=args, data=data.hex())), encoding="utf-8")
                print(f"Saved failing integer case to {dest}")
                raise
            counts[name] = counts.get(name, 0) + 1
            total += len(words)
    print(f"PASS: {index} integer functions vs Unicorn ({total} non-RET instructions), {counts}, seed={SEED}")
