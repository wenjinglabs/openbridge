"""Reproduce function runs using independent AArch64 emulation, including memory."""
import json
import random
import struct
import subprocess
import tempfile
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn import arm64_const as arm

BUILD = Path(__file__).resolve().parents[1] / "build"
RUNNER = BUILD / "ob-func.exe"
TEXT, EXIT, DATA, STACK, SIZE = 0x10000, 0x18000, 0x20000, 0x40000, 16384
SEED = 20261226


def observe(work, image, args, data=b"", budget=100000, *, cpu_model=None):
    guest = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    if cpu_model is not None:
        guest.ctl_set_cpu_model(cpu_model)
    guest.mem_map(TEXT, 4096)
    guest.mem_write(TEXT, image)
    guest.mem_map(DATA, SIZE)
    if data:
        guest.mem_write(DATA, data)
    guest.mem_map(STACK, SIZE)
    guest.reg_write(arm.UC_ARM64_REG_SP, STACK + SIZE)
    guest.reg_write(arm.UC_ARM64_REG_NZCV, 0)
    guest.reg_write(arm.UC_ARM64_REG_X30, EXIT)
    ids = [getattr(arm, f"UC_ARM64_REG_X{i}") for i in range(31)]
    for reg, value in zip(ids, args):
        guest.reg_write(reg, value)
    steps = 0

    def tick(*_):
        nonlocal steps
        steps += 1

    guest.hook_add(UC_HOOK_CODE, tick)
    guest.emu_start(TEXT, EXIT, count=budget)
    if guest.reg_read(arm.UC_ARM64_REG_PC) != EXIT:
        raise RuntimeError("oracle did not return")
    expected = dict(x=[guest.reg_read(reg) for reg in ids], pc=EXIT, steps=steps,
                    v=[guest.reg_read(getattr(arm, f"UC_ARM64_REG_Q{i}")) for i in range(32)],
                    nzcv=guest.reg_read(arm.UC_ARM64_REG_NZCV) >> 28,
                    fpsr=guest.reg_read(arm.UC_ARM64_REG_FPSR),
                    sp=guest.reg_read(arm.UC_ARM64_REG_SP),
                    data_hex=guest.mem_read(DATA, len(data)).hex() if data else "",
                    stack_hex=guest.mem_read(STACK, SIZE).hex())
    code_path, data_path = work / "code.bin", work / "data.bin"
    code_path.write_bytes(image)
    data_path.write_bytes(data)
    result = subprocess.run([RUNNER, code_path, "--data", data_path, "--stack", "--vectors",
                             "--budget", str(budget), *map(hex, args)],
                            capture_output=True, timeout=10)
    if result.returncode:
        raise RuntimeError(f"runner rc={result.returncode} {result.stderr[:200]} {result.stdout[:200]}")
    actual = json.loads(result.stdout)
    actual["x"] = [int(n, 16) for n in actual["x"]]
    actual["v"] = [int(n, 16) for n in actual["v"]]
    return expected, actual


def compare(work, image, args, data=b"", budget=100000):
    expected, actual = observe(work, image, args, data, budget)
    for key, wanted in expected.items():
        if actual[key] != wanted:
            raise AssertionError(f"mismatch in {key}")


def floating_vectors(rng):
    # Load three full Q registers. Every test uses the same bit patterns for
    # scalar FMADD/FMSUB and packed FMLA/FMLS, including a nonzero high half.
    for arrangement, flags, bits in [("2s", 0, 32), ("4s", 1 << 30, 32), ("2d", 0x40400000, 64)]:
        sign = 1 << (bits - 1)
        inf = 0x7f800000 if bits == 32 else 0x7ff0000000000000
        quiet = (sign - inf) >> 1
        one = 0x3f800000 if bits == 32 else 0x3ff0000000000000
        qnan, snan = inf | quiet | 17, inf | 23
        edge = [(0, inf, qnan), (inf, 0, snan), (inf, one, sign | inf),
                (snan, qnan, sign | snan), (qnan, snan, qnan), (qnan, sign | qnan, one),
                (one + 1, one - 2, sign | one), (sign, one, sign), (1, one, 1),
                (inf - 1, inf - 1, 0), (0, sign, 0), (one, 0, sign)]
        for trial in range(64):
            triples = [edge[(trial + i) % len(edge)] if trial < len(edge)
                       else tuple(rng.getrandbits(bits) for _ in range(3)) for i in range(128 // bits)]
            buf = b"".join(x.to_bytes(bits // 8, "little") for reg in zip(*triples) for x in reg)
            words = [0xad400400, 0x3dc0081f]  # q0, q1, q31
            for rd, op in enumerate((0x0e20d400, 0x0ea0d400, 0x2e20dc00, 0x2e20fc00), 2):
                words.append(op | flags | (1 << 16) | rd)
            for sub in (0, 1):
                words.append(0x1f017c00 | (flags & 0x400000) | (sub << 15) | (6 + sub))
                words.append(0x4ebf1fe0 | (8 + sub))  # mov v8/v9.16b, v31.16b
                words.append(0x0e21cc00 | flags | (sub << 23) | (8 + sub))
            words.extend([0x0e21cc00 | flags | (trial % 2), 0xd65f03c0])  # Rd aliases Rn or Rm
            yield "neon-fp-" + arrangement, struct.pack(f"<{len(words)}I", *words), [DATA], buf


def floating_control(rng):
    """Exercise all 512 scalar immediate encodings, flags and raw-bit selects."""
    for bits in (32, 64):
        precision = 0 if bits == 32 else 1 << 22
        for start in range(0, 256, 32):
            words = [0x1e201000 | precision | ((start + n) << 13) | n for n in range(32)]
            yield "fmov-imm", struct.pack("<33I", *words, 0xd65f03c0), [], b""
        sign = 1 << (bits - 1)
        inf = 0x7f800000 if bits == 32 else 0x7ff0000000000000
        values = [0, sign, 1, sign | 1, inf - 1, sign | (inf - 1), inf, sign | inf,
                  inf | 1, sign | inf | ((sign - inf) >> 1) | 77]
        pairs = [(a, b) for a in values for b in values]
        pairs += [(rng.getrandbits(bits), rng.getrandbits(bits)) for _ in range(28)]
        for i, (a, b) in enumerate(pairs):
            src = b"".join(word.to_bytes(bits // 8, "little") + rng.randbytes(16 - bits // 8)
                           for word in (a, b))
            words = [0x3dc00000, 0x3dc00401]  # ldr q0, [x0]; ldr q1, [x0,#16]
            words.append(0x1e212000 | precision | ((i & 1) << 4))
            for cond in range(16):
                words.append(0x1e210c00 | precision | (cond << 12) | (cond + 2))
            # Compare with zero and test aliasing. FCCMP checks both the
            # comparison result and a literal NZCV on the false path.
            words.append(0x1e202008 | precision | ((i & 2) << 3))
            words.append(0x1e210c00 | precision | ((i % 16) << 12) | (i & 1))
            words.append(0x1e210400 | precision | ((i % 16) << 12) | ((i >> 1) & 31))
            image = struct.pack(f"<{len(words)+1}I", *words, 0xd65f03c0)
            yield "fcmp-fcsel", image, [DATA], src


def integer_select(rng):
    for width in (32, 64):
        sf = (width == 64) << 31
        for op in range(4):
            for left, right in [(0, 0), (1, 2), (1 << (width-1), 1), (1, 1 << (width-1)), (2**64-1, 0)]:
                # Compare X0/X1, then evaluate all conditions against the same flags.
                words = [sf | 0x6b01001f]
                for cond in range(16):
                    word = sf | 0x1a800000 | ((op >> 1) << 30) | ((op & 1) << 10)
                    rn, rm = (31 if cond == 2 else 0), (31 if cond == 3 else 1)
                    words.append(word | (rm << 16) | (cond << 12) | (rn << 5) | (cond + 2))
                words.append(0xd65f03c0)
                yield "conditional-select", struct.pack("<18I", *words), [left, right], b""
            for shift_type in range(4):
                for shift in (0, 1, width // 2, width - 1):
                    base = sf | 0x0a010000 | (op << 29) | (shift_type << 22) | (shift << 10)
                    for inv in (0, 1):
                        word = base | (inv << 21)
                        args = [rng.getrandbits(64), rng.getrandbits(64)]
                        yield "logical-shifted", struct.pack("<2I", word, 0xd65f03c0), args, b""
        for src in (0, 0x80, 0xff, 0x1234567890abcdef, 2**64-1):
            for rd in (0, 31):
                word = sf | 0x72001c00 | rd
                yield "logical-immediate-flags", struct.pack("<2I", word, 0xd65f03c0), [src], b""


def cases():
    rng = random.Random(SEED)
    for name in ("array0", "array2", "records", "recursive"):
        image = (BUILD / f"{name}.bin").read_bytes()
        for n in [0, 1, 2, 17, 128, 511] + [rng.randrange(256) for _ in range(26)]:
            if name == "recursive":
                yield name, image, [n], b""
            elif name == "records":
                yield name, image, [DATA, DATA + n * 8, n], rng.randbytes(n * 16)
            else:
                yield name, image, [DATA, n, rng.getrandbits(32)], rng.randbytes(n * 4)
    # Every B.cond for each flag setting. A skipped increment leaves X4..X19 clear.
    masks = [0, 1, 0x7fffffff, 0x80000000, 0xffffffff, (1 << 63) - 1, 1 << 63, (1 << 64) - 1]
    for opcode in (0x2b010003, 0x6b010003, 0xab010003, 0xeb010003):
        words = [opcode]
        for cond in range(16):
            reg = 4 + cond
            words.extend([0x54000040 | cond, 0x91000400 | (reg << 5) | reg])
        words.append(0xd65f03c0)
        image = struct.pack(f"<{len(words)}I", *words)
        for a in masks:
            for b in masks:
                yield "conditions", image, [a, b], b""

    # Exercise all scalar arithmetic opcodes, aliasing, V31, and scalar
    # writes clearing upper bits. Compare the entire vector bank bit for bit.
    for wide in (False, True):
        size = int(wide) << 22
        move = 0x9e670000 if wide else 0x1e270000
        bits = 64 if wide else 32
        sign = 1 << (bits - 1)
        inf = 0x7ff0000000000000 if wide else 0x7f800000
        edges = [0, sign, 1, sign - inf, inf - 1, inf, inf | sign,
                 inf | 13, inf | ((sign - inf) >> 1) | 17, sign | inf | 21]
        for trial in range(64):
            a = edges[trial % len(edges)] if trial < 32 else rng.getrandbits(bits)
            b = edges[(trial + trial // 10 + 1) % len(edges)] if trial < 32 else rng.getrandbits(bits)
            words = [move | 31, move | 1 << 5 | 1]  # v31 <- x0, v1 <- x1
            for op in range(4):
                words.append(0x1e200800 | size | (op << 12) | (1 << 16) | (31 << 5) | (op + 2))
            words.extend([0x1e20c000 | size | (31 << 5) | 6,  # fabs
                          0x1e214000 | size | (1 << 5) | 7,   # fneg
                          0x1e204000 | size | (31 << 5) | 8,  # fmov
                          0x1e220000 | size | (2 << 5) | 9,   # scvtf w2
                          0x9e220000 | size | (2 << 5) | 10,  # scvtf x2
                          0x1e212800 | size | (31 << 5) | 1,  # fadd, dst aliases second input
                          0xd65f03c0])
            yield "scalar-fp", struct.pack(f"<{len(words)}I", *words), [a, b, rng.getrandbits(64)], b""

    # Reload nonzero high halves before each operation. Rotate Rd through
    # distinct, left-alias, right-alias and all-alias arrangements.
    for q in (0, 1):
        flag = q << 30
        forms = [0x0e201c00 | (u << 29) | (sz << 22) for u in range(2) for sz in range(4)]
        for size in range(3 + q):
            forms.extend([0x0e208400 | (size << 22), 0x2e208400 | (size << 22)])
        for op in forms:
            for rd, rn, rm in [(31, 0, 1), (0, 0, 1), (1, 0, 1), (31, 31, 31)]:
                words = [0xad400400, 0x3dc0081f,  # ldp q0,q1,[x0]; ldr q31,[x0,#32]
                         op | flag | (rm << 16) | (rn << 5) | rd,
                         0x3d800c00 | rd, 0xd65f03c0]
                yield "neon-alu", struct.pack("<5I", *words), [DATA], rng.randbytes(64)
        for size in range(3 + q):
            for reg in (1, 31):
                words = [0x3dc0001f, 0x0e000c1f | flag | (1 << (16 + size)) | (reg << 5), 0xd65f03c0]
                yield "neon-dup", struct.pack("<3I", *words), [DATA, rng.getrandbits(64)], rng.randbytes(16)
    for bit in (0, 3, 31, 32, 63):
        for flag in (0, 1):
            for value in (0, 1 << bit):
                test = 0x36000040 | ((bit >> 5) << 31) | ((bit & 31) << 19) | (flag << 24)
                yield "tbz", struct.pack("<3I", test, 0x91000421, 0xd65f03c0), [value], b""
    yield from floating_vectors(rng)
    yield from floating_control(random.Random(SEED + 2))
    yield from integer_select(random.Random(SEED + 1))
    # LDR/STR with W or X register offsets. Include high bits ignored by
    # UXTW/SXTW and negative indices wrapping back into the data buffer.
    for vector in (0, 1):
        for scale in range(4 + vector):
            for extend in (2, 3, 6, 7):
                for scaled in (0, 1):
                    base = 0x38200800 | (vector << 26) | ((scale % 4) << 30) | ((scale // 4) << 23)
                    base |= (extend << 13) | (scaled << 12)
                    load = base | (1 << 22) | (1 << 16) | 3
                    store = base | (2 << 16) | 3
                    index = -1 if extend >= 6 else 1
                    if extend in (2, 6):
                        index = (index & 0xffffffff) | (0x98765432 << 32)
                    args = [DATA + 32, index & (2**64 - 1), 3]
                    yield "indexed-memory", struct.pack("<3I", load, store, 0xd65f03c0), args, rng.randbytes(128)
    for extend in (2, 3, 6, 7):
        load = 0xb8a10802 | (extend << 13)
        yield "indexed-ldrsw", struct.pack("<2I", load, 0xd65f03c0), [DATA, 1], b"\x01\x02\x03\x04\x85"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        for index, (name, code, args, data) in enumerate(cases(), start=1):
            try:
                compare(Path(tmp), code, args, data)
            except Exception:
                failure = BUILD / "failed-function.json"
                failure.write_text(json.dumps(dict(seed=SEED, index=index, name=name, code=code.hex(),
                                                   args=args, data=data.hex())), encoding="utf-8")
                print(f"saved failing case {index} to {failure}")
                raise
    print(f"PASS: {index} functions vs Unicorn, registers, flags, PC, SP, steps, data and stack, seed={SEED}")
