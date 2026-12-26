"""Assemble each instruction with the NDK and check all visible registers and bytes."""
import argparse
import random
import struct
import subprocess
import tempfile
from pathlib import Path

from function_oracle import BUILD, DATA, arm, observe

SEED = 50401


def samples():
    rng = random.Random(SEED)
    for width, suffix, reg in ((1, "b", "w"), (2, "h", "w"), (4, "", "w"), (8, "", "x")):
        sign = 1 << (width * 8 - 1)
        for order in ("", "a", "l", "al"):
            for mnemonic in ("ldadd", "ldclr", "ldeor", "ldset", "ldsmax", "ldsmin", "ldumax", "ldumin", "swp"):
                for dst in ("3", "1", "zr", "0"):
                    data = bytes([255]) * 32 if dst == "1" else rng.randbytes(32)
                    arg = sign if dst == "3" else rng.getrandbits(64)
                    code = f"{mnemonic}{order}{suffix} {reg}1, {reg}{dst}, [x0]"
                    yield code, [DATA, arg, rng.getrandbits(64), 0xffffffffffffffff], data
            for fail in (False, True):
                data = rng.randbytes(32)
                value = int.from_bytes(data[:width], "little") ^ fail
                code = f"cas{order}{suffix} {reg}1, {reg}2, [x0]"
                yield code, [DATA, value, rng.getrandbits(64)], data
        for mnemonic in ("ldar", "ldapr"):
            code = f"stlr{suffix} {reg}1, [x0]\n{mnemonic}{suffix} {reg}2, [x0]"
            yield code, [DATA, rng.getrandbits(64), rng.getrandbits(64)], rng.randbytes(32)
        for acquire in ("", "a"):
            for release in ("", "l"):
                load = f"ld{acquire}xr{suffix} {reg}1, [x0]"
                store = f"st{release}xr{suffix} w2, {reg}3, [x0]"
                for body in (f"{load}\n{store}", f"{load}\nclrex #7\n{store}", f"{load}\n{store}\n{store}",
                             f"{load}\ndmb ish\n{store}\ndsb sy\nisb", f"{load}\nst{release}xr{suffix} w2, {reg}3, [x4]"):
                    yield body, [DATA, 99, 99, rng.getrandbits(64), DATA + 16], rng.randbytes(32)
        if width < 4:
            continue
        for order in ("", "a", "l", "al"):
            for part in (0, 1, 2):
                data = rng.randbytes(32)
                expected = [int.from_bytes(data[i * width:(i+1) * width], "little") ^ int(part == i)
                            for i in range(2)]
                yield f"casp{order} {reg}2, {reg}3, {reg}4, {reg}5, [x0]", [
                    DATA, 11, *expected, rng.getrandbits(64), rng.getrandbits(64)], data
        for load in ("ldxp", "ldaxp"):
            for store in ("stxp", "stlxp"):
                for clear in ("", "clrex\n"):
                    yield (f"{load} {reg}2, {reg}3, [x0]\n{clear}{store} w6, {reg}4, {reg}5, [x0]",
                           [DATA, 11, 12, 13, rng.getrandbits(64), rng.getrandbits(64), 16], rng.randbytes(32))
    yield "sub sp, sp, #16\nstlr x1, [sp]\nldar x2, [sp]\nadd sp, sp, #16", [0, 4321], b""


def qemu_results(llvm, folder, cases, qemu, distro):
    # No C library or guest filesystem is needed. Embed the very same bytes
    # assembled for Unicorn, and return a fixed record per test via stdout.
    source, exe = folder / "independent.s", folder / "independent"
    records = [".data", ".balign 16", ".zero 32"]
    code = [".text", ".global _start", "_start:", "mov x20, #0x20000", "add x21, x20, #32"]
    for _, args, data, image in cases:
        records.append(".quad " + ", ".join(map(str, args + [0] * (8 - len(args)))))
        records.append(".byte " + ", ".join(map(str, data.ljust(32, b"\0"))))
        code.extend(["ldp x0,x1,[x21]", "ldp x2,x3,[x21,#16]", "ldp x4,x5,[x21,#32]",
                     "ldr x6,[x21,#48]", "ldp q0,q1,[x21,#64]", "stp q0,q1,[x20]", "msr nzcv,xzr"])
        assert image[-4:] == bytes.fromhex("c0035fd6")
        code.extend(f".inst 0x{word:08x}" for word, in struct.iter_unpack("<I", image[:-4]))
        code.extend(["mrs x7,nzcv", "stp x0,x1,[x21]", "stp x2,x3,[x21,#16]", "stp x4,x5,[x21,#32]",
                     "stp x6,x7,[x21,#48]", "ldp q0,q1,[x20]", "stp q0,q1,[x21,#64]", "add x21,x21,#96"])
    code.extend(["add x1,x20,#32", "1:", "mov x0,#1", "sub x2,x21,x1", "mov x8,#64", "svc #0",
                 "cmp x0,#0", "b.le 2f", "add x1,x1,x0", "cmp x1,x21", "b.lo 1b", "mov x0,#0",
                 "2:", "mov x8,#93", "svc #0"])
    source.write_text("\n".join(records + code) + "\n", encoding="ascii")
    subprocess.run([llvm / "clang.exe", "--target=aarch64-linux-gnu", "-fuse-ld=lld", "-nostdlib", "-static",
                    "-Wl,--section-start=.data=0x20000,-Ttext=0x400000", source, "-o", exe], check=True, timeout=30)
    launch = ["wsl.exe", "-d", distro, "--"] if distro else []
    raw = subprocess.check_output([*launch, qemu, "-cpu", "max", exe.relative_to(BUILD.parent).as_posix()],
                                  cwd=BUILD.parent, timeout=40)
    if len(raw) != 96 * len(cases):
        raise ValueError(f"partial result from QEMU: {len(raw)}")
    return list(struct.iter_unpack("<8Q32s", raw))


def signed_minmax(code, args, data):
    op, rest = code.split(" ", 1)
    width = 1 if op.endswith("b") else 2 if op.endswith("h") else 8 if rest.startswith("x") else 4
    x = int.from_bytes(data[:width], "little", signed=True)
    y = int.from_bytes(args[1].to_bytes(8, "little")[:width], "little", signed=True)
    result = max(x, y) if op.startswith("ldsmax") else min(x, y)
    return (result.to_bytes(width, "little", signed=True) + data[width:]).hex()


def test(llvm, folder, qemu, distro):
    asm = folder / "atomic.s"
    obj = folder / "atomic.o"
    raw = folder / "atomic.bin"
    tests = list(samples())
    asm.write_text(".text\n" + "".join(code + "\nret\n" for code, *_ in tests), encoding="ascii")
    subprocess.run([llvm / "clang.exe", "--target=aarch64-linux-android29", "-march=armv8.3-a",
                    "-c", asm, "-o", obj], check=True, timeout=30)
    subprocess.run([llvm / "llvm-objcopy.exe", "-O", "binary", "--only-section=.text", obj, raw],
                   check=True, timeout=30)
    binary = raw.read_bytes()
    pos = 0
    cases = []
    for code, args, data in tests:
        size = (len(code.splitlines()) + 1) * 4
        cases.append((code, args, data, binary[pos:pos + size]))
        pos += size
    if pos != len(binary):
        raise AssertionError("unaccounted assembly bytes")
    reference = qemu_results(llvm, folder, cases, qemu, distro) if qemu else []
    differences = 0
    for index, (code, args, data, image) in enumerate(cases):
        try:
            expected, actual = observe(folder, image, args, data, cpu_model=arm.UC_CPU_ARM64_MAX)
            if reference:
                row = reference[index]
                if (actual["x"][:7] != list(row[:7]) or actual["nzcv"] != row[7] >> 28 or
                        actual["data_hex"] != row[8][:len(data)].hex()):
                    raise AssertionError(("QEMU mismatch", row, actual["x"][:7], actual["data_hex"]))
            if code.startswith(("ldsmax", "ldsmin")):
                # Unicorn 2.1.4 treats some signed min/max forms as unsigned.
                # Compute the byte result with Python signed integers instead.
                result = signed_minmax(code, args, data)
                differences += int(result != expected["data_hex"])
                if result != actual["data_hex"]:
                    raise AssertionError(("signed reference", result, actual["data_hex"]))
                del expected["data_hex"]
            for key, wanted in expected.items():
                if actual[key] != wanted:
                    raise AssertionError(f"Unicorn mismatch in {key}")
        except Exception as e:
            raise AssertionError((SEED, index, code, args, data.hex())) from e
    print(f"PASS: {len(tests)} NDK atomic functions vs Unicorn + Python signed min/max, "
          f"Unicorn signed differences={differences}, QEMU checks={len(reference)}, seed={SEED}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("llvm", type=Path)
    parser.add_argument("--qemu", help="optional qemu-aarch64 executable")
    parser.add_argument("--wsl", help="run QEMU inside this WSL distribution")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=BUILD) as tmp:
        test(args.llvm, Path(tmp), args.qemu, args.wsl)
