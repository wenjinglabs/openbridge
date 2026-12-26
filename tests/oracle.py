"""Compare full register files against Unicorn using independently assembled NDK input."""
import argparse
import json
import random
import subprocess
import tempfile
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn import arm64_const


def program(rng):
    lines = ["nop"]
    for _ in range(48):
        prefix = rng.choice(["w", "x"])
        def reg(zero=True):
            index = rng.randrange(32 if zero else 31)
            return prefix + ("zr" if index == 31 else str(index))
        form = rng.randrange(4)
        if form == 0:
            op = rng.choice(["add", "sub", "orr", "and", "eor"])
            lines.append(f"{op} {reg()}, {reg()}, {reg()}")
        elif form == 1:
            op = rng.choice(["add", "sub"])
            lines.append(f"{op} {reg(False)}, {reg(False)}, #{rng.randrange(4096)}, lsl #{rng.choice([0, 12])}")
        elif form == 2:
            op = rng.choice(["movz", "movn", "movk"])
            shift = 16 * rng.randrange(2 if prefix == "w" else 4)
            lines.append(f"{op} {reg()}, #{rng.randrange(65536)}, lsl #{shift}")
        else:
            op = rng.choice(["and", "orr", "eor"])
            width = 32 if prefix == "w" else 64
            period = 1 << rng.randrange(1, width.bit_length())
            bits = (1 << rng.randrange(1, period)) - 1
            rot = rng.randrange(period)
            pattern = ((bits >> rot) | (bits << (period - rot))) & ((1 << period) - 1)
            mask = sum(pattern << pos for pos in range(0, width, period))
            lines.append(f"{op} {reg(False)}, {reg(False)}, #{mask:#x}")
    return lines + ["ret"]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("runner", type=Path)
    parser.add_argument("llvm", type=Path, help="directory containing NDK clang and llvm-objcopy")
    parser.add_argument("--count", type=int, default=100)
    parser.add_argument("--seed", type=int, default=2026)
    args = parser.parse_args()
    if not 1 <= args.count <= 10000:
        parser.error("count must be 1..10000")
    rng = random.Random(args.seed)
    blocks = [program(rng) for _ in range(args.count)]
    ids = [getattr(arm64_const, f"UC_ARM64_REG_X{i}") for i in range(31)]
    with tempfile.TemporaryDirectory() as tmp:
        source, obj, raw, single = [Path(tmp, f) for f in ("test.S", "test.o", "all.bin", "one.bin")]
        source.write_text(".text\n" + "".join("\n".join(b) + "\n" for b in blocks), encoding="ascii")
        subprocess.run([args.llvm / "clang", "--target=aarch64-linux-android28", "-c", source, "-o", obj], check=True)
        subprocess.run([args.llvm / "llvm-objcopy", "-O", "binary", "--only-section=.text", obj, raw], check=True)
        code = raw.read_bytes()
        size = len(blocks[0]) * 4
        if len(code) != size * args.count:
            raise ValueError("unexpected pseudo-instruction expansion")
        for i in range(args.count):
            block = code[i * size:(i + 1) * size]
            single.write_bytes(block)
            initial = [rng.getrandbits(64) for _ in ids]
            arm = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
            base = 0x10000
            arm.mem_map(base, 4096)
            arm.mem_write(base, block)
            for reg, value in zip(ids, initial):
                arm.reg_write(reg, value)
            # The terminal RET is a block delimiter in M1, never jump to a random X30.
            arm.emu_start(base, base + size - 4, count=len(blocks[i]) - 1)
            expected = [arm.reg_read(reg) for reg in ids]
            raw_out = subprocess.check_output([args.runner.resolve(), single, *map(hex, initial)])
            actual = [int(x, 16) for x in json.loads(raw_out)["x"]]
            if actual != expected:
                raise AssertionError(f"seed={args.seed} block={i} expected={expected} actual={actual}")
    print(f"PASS: {args.count} NDK-assembled blocks vs Unicorn, 31 registers each, seed={args.seed}")


if __name__ == "__main__":
    main()
