"""Compare initialization and teardown with independently loaded NDK DSOs."""
import io
import json
import random
import subprocess

from elftools.elf.elffile import ELFFile
from elf_oracle import BIAS, BUILD, DATA, RUNNER, reference
from link_oracle import prepare

NAMES = ["libinit_root.so", "libinit_middle.so", "libinit_base.so"]
SEED = 30701


def compare(names, unload):
    segments, pointers, bindings, definitions = prepare(names)
    slots = dict(pointers)
    plan = []
    # The fixture's dependency order is known independently. Discover the
    # constructors from symbols and section headers, not the dynamic tags.
    for index, init in [(2, "base_init"), (1, None), (0, "root_init")]:
        elf = ELFFile(io.BytesIO((BUILD / names[index]).read_bytes()))
        if init:
            plan.append(dict(module=index, kind="DT_INIT", address=definitions[init][1], slot=0))
        section = elf.get_section_by_name(".init_array")
        for off in range(0, section["sh_size"], 8):
            slot = BIAS + index * 0x800000 + section["sh_addr"] + off
            plan.append(dict(module=index, kind="DT_INIT_ARRAY", address=slots[slot], slot=slot))

    cleanup = []
    if unload:
        for index, fini in [(0, "root_fini"), (1, None), (2, "base_fini")]:
            elf = ELFFile(io.BytesIO((BUILD / names[index]).read_bytes()))
            section = elf.get_section_by_name(".fini_array")
            for off in reversed(range(0, section["sh_size"], 8)):
                slot = BIAS + index * 0x800000 + section["sh_addr"] + off
                cleanup.append(dict(module=index, kind="DT_FINI_ARRAY", address=slots[slot], slot=slot))
            if fini:
                cleanup.append(dict(module=index, kind="DT_FINI", address=definitions[fini][1], slot=0))
    buf = BUILD / "values.bin"
    data = buf.read_bytes() if unload else b""
    options = ["--data", buf] if unload else []
    symbol = "capture_trace" if unload else "next_trace"
    rng = random.Random(SEED)
    args = [0, 1, 5, (1 << 64) - 1] + [rng.getrandbits(64) for _ in range(60)]
    for value in args:
        registers = [DATA, value] if unload else [value]
        expected = reference(segments, pointers, definitions[symbol][1], registers, data,
                             constructors=plan, destructors=cleanup, vectors=True)
        result = json.loads(subprocess.check_output(
            [RUNNER, BUILD / names[0], "--lib-dir", BUILD, "--symbol", symbol, "--stack",
             "--module-data", "--vectors", *options, *map(hex, registers)], timeout=8))
        for key in ("x", "v"):
            result[key] = [int(v, 16) for v in result[key]]
        for key, item in dict(expected, constructors=plan, destructors=cleanup, bindings=bindings, closed=True).items():
            if result[key] != item:
                raise AssertionError((key, value, SEED))
    print(f"PASS: {len(args)} {symbol} three-library runs vs pyelftools + Unicorn, seed={SEED}")


if __name__ == "__main__":
    compare(NAMES, False)
    compare([name.replace("libinit_", "libfini_") for name in NAMES], True)
