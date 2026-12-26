"""Reconstruct TLS blocks using the NDK fixture sections and execute with Unicorn."""
import io
import random

from elftools.elf.elffile import ELFFile
from elf_checks import BUILD, run
from elf_oracle import BIAS, DATA, reference
from link_oracle import prepare

SEED = 30901


def compare(names):
    modules = [ELFFile(io.BytesIO((BUILD / name).read_bytes())) for name in names]
    tls = []
    cursor = 0x80040
    for elf in modules:
        init = elf.get_section_by_name(".tdata")
        zero = elf.get_section_by_name(".tbss")
        align = max(init["sh_addralign"] if init else 1, zero["sh_addralign"])
        base = (cursor + align - 1) // align * align
        length = zero["sh_addr"] + zero["sh_size"] - (init or zero)["sh_addr"]
        tls.append((base, length, init.data() if init else b""))
        cursor = base + length
    segments, pointers, bindings, definitions = prepare(names, [b for b, _, _ in tls])
    slots = dict(pointers)
    constructors, destructors = [], []
    for i, elf in enumerate(modules):
        for section, plan in ((".init_array", constructors), (".fini_array", destructors)):
            table = elf.get_section_by_name(section)
            if table:
                assert table["sh_size"] == 8
                slot = BIAS + i * 0x800000 + table["sh_addr"]
                plan.append(dict(address=slots[slot], slot=slot, module=i, kind="DT_" + section[1:].upper()))
    constructors.reverse()
    symbol = "tls_step" if len(names) == 2 else "tls_bump"
    rng = random.Random(SEED)
    data = (BUILD / "values.bin").read_bytes()
    values = [0, 1, 5, 2**64 - 1] + [rng.getrandbits(64) for _ in range(60)]
    for value in values:
        args = [DATA, value] if len(names) == 2 else [value]
        expected = reference(segments, pointers, definitions[symbol][1], args, data, vectors=True,
                             constructors=constructors, destructors=destructors, tls=tls)
        out = run(BUILD / names[0], "--lib-dir", BUILD, "--symbol", symbol, "--stack", "--data",
                  BUILD / "values.bin", "--module-data", "--tls-data", "--vectors", *map(hex, args))
        for key in ("x", "v"):
            out[key] = [int(v, 16) for v in out[key]]
        for key, result in dict(expected, constructors=constructors, destructors=destructors,
                                bindings=bindings, closed=True).items():
            if out[key] != result:
                raise AssertionError((names, value, key, SEED, str(out[key])[:180], str(result)[:180]))
    print(f"PASS: {len(values)} {names[0]} TLS runs vs pyelftools + Unicorn, seed={SEED}")


if __name__ == "__main__":
    compare(["libtls_root.so", "libtls_base.so"])
    compare(["libtls_ie.so", "libtls_base.so"])
    compare(["libtls_zero.so"])
