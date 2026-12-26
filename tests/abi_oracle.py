"""An NDK caller running on Unicorn supplies the expected ABI layout and results."""
import io
import json
import random
import struct
import subprocess
import tempfile
from pathlib import Path

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn import arm64_const as arm
from elf_oracle import BIAS, BUILD, DATA, EXIT, RUNNER, SIZE, STACK

INPUT = 0x30000
MASK = (1 << 64) - 1
SEED = 30501
SPECS = {
    "split11": (["u64"] * 11, "pair64", 32),
    "mixed": ("i8 u8 i16 u16 i32 u32 i64 u64 i32 u32".split(), "u64", 16),
    "pair_boundary": (["u64"] * 7 + ["pair64", "u64"], "pair64", 32),
    "write_last": (["u64"] * 8 + ["ptr"], "void", 16),
    "advance": (["ptr"], "ptr", 0),
    "difference": (["i32", "i32"], "i32", 0),
    "wide": (["u64", "u128", "u64"], "u128", 0),
    "in_registers": (["u64", "pair64", "u64"], "pair64", 0),
    "wide_stack": (["u64"] * 9 + ["u128", "u64"], "pair64", 48),
    "blend": (["f32"] * 3, "f32", 0),
    "ratio": (["f64"] * 2, "f64", 0),
    "weighted": ("i32 f32 f64 i32 f32".split(), "f64", 0),
    "narrow": (["f64"], "f32", 0),
    "sum10": (["f64"] * 10, "f64", 16),
    "update": (["ptr", "f32", "f32"], "f32", 0),
    "spill": (["f32", "i32"] * 9 + ["f64"], "f64", 32),
}


def fixture():
    elf = ELFFile(io.BytesIO((BUILD / "libabi_caller.so").read_bytes()))
    if elf.get_section_by_name(".rela.dyn") or elf.get_section_by_name(".rela.plt"):
        raise ValueError("reference fixture must be statically bound")
    functions = {s.name: BIAS + s["st_value"] for s in elf.get_section_by_name(".dynsym").iter_symbols()}
    segments = [(BIAS + seg["p_vaddr"], seg["p_memsz"], seg.data())
                for seg in elf.iter_segments() if seg["p_type"] == "PT_LOAD"]
    return functions, segments


def reference(image, name, words, data, returns):
    functions, segments = image
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    for addr, size, payload in segments:
        page = addr & ~4095
        cpu.mem_map(page, (addr - page + size + 4095) & ~4095)
        cpu.mem_write(addr, payload)
    cpu.mem_map(STACK, SIZE)
    cpu.mem_map(DATA, SIZE)
    cpu.mem_write(DATA, data)
    cpu.mem_map(INPUT, 4096)
    cpu.mem_write(INPUT, struct.pack(f"<{len(words)}Q", *words))
    # Our only argument to the compiler-generated wrapper is a pointer to the input.
    cpu.reg_write(arm.UC_ARM64_REG_X0, INPUT)
    cpu.reg_write(arm.UC_ARM64_REG_SP, STACK + SIZE)
    cpu.reg_write(arm.UC_ARM64_REG_X30, EXIT)
    entries = []

    def capture(uc, _address, _size, _user):
        sp = uc.reg_read(arm.UC_ARM64_REG_SP)
        if sp % 16:
            raise AssertionError("NDK caller stack alignment")
        entries.append(sp)

    target = functions[name]
    cpu.hook_add(UC_HOOK_CODE, capture, begin=target, end=target)
    cpu.emu_start(functions["call_" + name], EXIT, count=1000)
    if len(entries) != 1 or cpu.reg_read(arm.UC_ARM64_REG_PC) != EXIT:
        raise AssertionError("compiler did not execute exactly one call")
    lo, hi = cpu.reg_read(arm.UC_ARM64_REG_X0), cpu.reg_read(arm.UC_ARM64_REG_X1)
    if returns == "void":
        value = None
    elif returns in ("f32", "f64"):
        bits = int(returns[1:])
        raw = cpu.reg_read(arm.UC_ARM64_REG_Q0) & ((1 << bits) - 1)
        value = f"0x{raw:0{bits // 4}x}"
    elif returns in ("pair64", "u128"):
        value = [str(lo), str(hi)]
    elif returns == "i32":
        value = str(((lo & 0xffffffff) ^ 0x80000000) - 0x80000000)
    else:
        value = str(lo)
    return value, cpu.mem_read(DATA, len(data)).hex()


def inputs(rng, types, trial):
    words = []
    args = []
    for index, kind in enumerate(types):
        if kind == "ptr":
            offset = rng.choice([0, 8, 16])
            words.append(DATA + offset)
            text = f"data+{offset}"
        elif kind in ("f32", "f64"):
            bits = int(kind[1:])
            sign = 1 << (bits - 1)
            inf = 0x7f800000 if bits == 32 else 0x7ff0000000000000
            quiet = (sign - inf) >> 1
            edge = [0, sign, 1, sign | 1, inf - 1, inf, inf | sign,
                    inf | quiet | 13, inf | 42, sign | inf | quiet | 7]
            raw = edge[(trial + index) % len(edge)] if trial < len(edge) else rng.getrandbits(bits)
            words.append(raw)
            text = hex(raw)
        elif kind in ("pair64", "u128"):
            lo, hi = rng.getrandbits(64), rng.getrandbits(64)
            words.extend([lo, hi])
            text = f"{lo},{hi}"
        else:
            bits = int(kind[1:])
            minimum = -(1 << (bits - 1)) if kind[0] == "i" else 0
            maximum = minimum + (1 << bits) - 1
            value = [minimum, maximum, 0, 1][trial] if trial < 4 else rng.randint(minimum, maximum)
            words.append(value & MASK)
            text = str(value)
        args.extend(["--arg", f"{kind}:{text}"])
    return words, args


def main(data_path):
    image = fixture()
    rng = random.Random(SEED)
    total = 0
    for name, (types, returns, space) in SPECS.items():
        for trial in range(32):
            data = rng.randbytes(32)
            data_path.write_bytes(data)
            words, args = inputs(rng, types, trial)
            value, data_hex = reference(image, name, words, data, returns)
            response = subprocess.check_output([RUNNER, BUILD / "libabi.so", "--symbol", name, "--data",
                                                data_path, *args, "--returns", returns], timeout=5)
            result = json.loads(response)
            call = result["call"]
            actual = call["bits"] if returns.startswith("f") else call["value"]
            if (actual != value or result["data_hex"] != data_hex or call["stack_bytes"] != space or
                    result["sp"] != STACK + SIZE - space or call["argc"] != len(types)):
                raise AssertionError((name, trial, args, value, call, SEED))
            total += 1
    print(f"PASS: {total} typed calls vs independent NDK callers on Unicorn, seed={SEED}")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(tmp) / "data.bin")
