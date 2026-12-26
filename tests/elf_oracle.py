"""Independent section-based pyelftools loader plus Unicorn for the two NDK DSOs."""
import io
import json
import random
import struct
import subprocess
import tempfile
from pathlib import Path

from elftools.elf.elffile import ELFFile
from unicorn import UC_ARCH_ARM64, UC_HOOK_CODE, UC_MODE_ARM, Uc
from unicorn import arm64_const as arm

BUILD = Path(__file__).resolve().parents[1] / "build"
RUNNER = BUILD / "ob-func.exe"
BIAS, EXIT, DATA, STACK, SIZE = 0x100000, 0x18000, 0x20000, 0x40000, 16384
SEED = 30301


def load_library(path):
    elf = ELFFile(io.BytesIO(path.read_bytes()))
    exports = {s.name: BIAS + s["st_value"] for s in elf.get_section_by_name(".dynsym").iter_symbols()
               if s["st_info"]["type"] == "STT_FUNC" and s["st_shndx"] != "SHN_UNDEF"}
    segments = [(BIAS + ph["p_vaddr"], ph["p_memsz"], ph.data(), ph["p_flags"])
                for ph in elf.iter_segments() if ph["p_type"] == "PT_LOAD"]
    rela = elf.get_section_by_name(".rela.dyn")
    pointers = []
    if rela is not None:
        for r in rela.iter_relocations():
            if r["r_info_type"] != 1027 or r["r_info_sym"] != 0:
                raise ValueError("unexpected fixture relocation")
            pointers.append((BIAS + r["r_offset"], BIAS + r["r_addend"]))
    info = json.loads(subprocess.check_output([RUNNER, path, "--exports"], timeout=5))
    if {s["name"]: s["address"] for s in info["exports"]} != exports:
        raise AssertionError("symbol addresses differ")
    if (info["relocations"], info["segments"]) != (len(pointers), len(segments)):
        raise AssertionError("load information differs")
    return exports, segments, pointers


def reference(segments, pointers, entry, args, data, *, vectors=False, constructors=(), destructors=(), tls=()):
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    cpu.mem_map(DATA, SIZE)
    cpu.mem_map(STACK, SIZE)
    if data:
        cpu.mem_write(DATA, data)
    for base, size, contents, _ in segments:
        start = base & ~4095
        cpu.mem_map(start, (base - start + size + 4095) & ~4095)
        cpu.mem_write(base, contents)
    for offset, value in pointers:
        cpu.mem_write(offset, struct.pack("<Q", value))
    if tls:
        cpu.reg_write(arm.UC_ARM64_REG_TPIDR_EL0, 0x80000)
        cpu.mem_map(0x80000, 0x80000)
        for base, size, initial in tls:
            if initial:
                cpu.mem_write(base, initial)
        cpu.mem_map(0x19000, 4096)
        cpu.mem_write(0x19000, bytes.fromhex("000440f9c0035fd6"))  # ldr x0, [x0,#8] / ret
    ids = [getattr(arm, f"UC_ARM64_REG_X{i}") for i in range(31)]
    cpu.reg_write(arm.UC_ARM64_REG_X30, EXIT)
    cpu.reg_write(arm.UC_ARM64_REG_SP, STACK + SIZE)
    cpu.reg_write(arm.UC_ARM64_REG_NZCV, 0)
    steps = 0

    def tick(*_):
        nonlocal steps
        steps += 1

    cpu.hook_add(UC_HOOK_CODE, tick)
    if constructors or destructors:
        startup = cpu.context_save()
        for ctor in constructors:
            cpu.context_restore(startup)
            cpu.emu_start(ctor["address"], EXIT, count=100000 - steps)
            if cpu.reg_read(arm.UC_ARM64_REG_PC) != EXIT or steps >= 100000:
                raise RuntimeError("constructor did not return within budget")
        cpu.context_restore(startup)
        cpu.mem_write(STACK, bytes(SIZE))
    init_steps = steps
    for reg, value in zip(ids, args):
        cpu.reg_write(reg, value)
    cpu.emu_start(entry, EXIT, count=100000 - steps)
    if cpu.reg_read(arm.UC_ARM64_REG_PC) != EXIT:
        raise RuntimeError("Unicorn failed to return")
    result = dict(x=[cpu.reg_read(i) for i in ids], pc=EXIT, entry=entry, steps=steps,
                sp=cpu.reg_read(arm.UC_ARM64_REG_SP), nzcv=cpu.reg_read(arm.UC_ARM64_REG_NZCV) >> 28,
                fpsr=cpu.reg_read(arm.UC_ARM64_REG_FPSR),
                data_hex=cpu.mem_read(DATA, len(data)).hex() if data else "",
                stack_hex=cpu.mem_read(STACK, SIZE).hex(),
                module_data=[dict(base=b, hex=cpu.mem_read(b, n).hex())
                             for b, n, _, flags in segments if flags & 2])
    if vectors:
        result["v"] = [cpu.reg_read(getattr(arm, f"UC_ARM64_REG_Q{i}")) for i in range(32)]
    if tls:
        result["tp"] = cpu.reg_read(arm.UC_ARM64_REG_TPIDR_EL0)
        result["tls_data"] = [dict(base=b, hex=cpu.mem_read(b, n).hex()) for b, n, _ in tls]
    if constructors:
        result["init_steps"] = init_steps
    if destructors:
        cpu.mem_write(STACK, bytes(SIZE))
        for hook in destructors:
            cpu.context_restore(startup)
            cpu.emu_start(hook["address"], EXIT, count=100000 - steps)
            if cpu.reg_read(arm.UC_ARM64_REG_PC) != EXIT or steps >= 100000:
                raise RuntimeError("destructor did not return within budget")
        result["final_module_data"] = [dict(base=b, hex=cpu.mem_read(b, n).hex())
                                       for b, n, _, flags in segments if flags & 2]
        result["data_hex"] = cpu.mem_read(DATA, len(data)).hex() if data else ""
        result["fini_steps"] = steps - result["steps"]
        result["steps"] = steps
        if tls:
            result["final_tls_data"] = [dict(base=b, hex=cpu.mem_read(b, n).hex()) for b, n, _ in tls]
    return result


def cases(name, rng):
    for n in [0, 1, 2, 17, 127, 511] + [rng.randrange(256) for _ in range(26)]:
        if name == "transform":
            yield [DATA, n, rng.getrandbits(32)], rng.randbytes(n * 4)
        elif name == "copy_records":
            yield [DATA, DATA + n * 8, n], rng.randbytes(n * 16)
        elif name == "recursive_sum":
            yield [n], b""
        elif name in ("accumulate", "accumulate_twice"):
            yield [{0: 0, 1: 1, 2: 2**64 - 1}.get(n, rng.getrandbits(64))], b""
        else:
            raise AssertionError("unrecognized fixture")


def main(data_path):
    rng = random.Random(SEED)
    count = 0
    raw_count = 0
    for library in ("libob.so", "libplain.so"):
        path = BUILD / library
        exports, segments, pointers = load_library(path)
        for name, entry in sorted(exports.items()):
            for index, (args, data) in enumerate(cases(name, rng)):
                data_path.write_bytes(data)
                inputs = ["--data", data_path, "--stack", *map(hex, args)]
                expected = reference(segments, pointers, entry, args, data)
                output = subprocess.check_output([RUNNER, path, "--symbol", name, "--module-data", *inputs],
                                                 timeout=5)
                actual = json.loads(output)
                actual["x"] = [int(x, 16) for x in actual["x"]]
                for key, value in expected.items():
                    if actual[key] != value:
                        raise AssertionError((library, name, index, SEED, key))
                count += 1
                if name == "transform":
                    raw = json.loads(subprocess.check_output([RUNNER, BUILD / "array2.bin", *inputs], timeout=5))
                    if any(raw[k] != actual[k] for k in ("steps", "pc", "nzcv", "sp", "stack_hex", "data_hex")) or \
                            [int(x, 16) for x in raw["x"]] != actual["x"]:
                        raise AssertionError(("ELF vs M2", library, index))
                    raw_count += 1
    print(f"PASS: {count} ELF runs vs pyelftools + Unicorn, {raw_count} transform runs vs M2, seed={SEED}")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        main(Path(temp) / "data.bin")
