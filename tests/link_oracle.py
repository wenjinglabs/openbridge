"""Link our fixed fixture sets via section headers, then compare with real ARM64 semantics."""
import io
import json
import random
import subprocess
from elftools.elf.elffile import ELFFile
from elf_oracle import BIAS, BUILD, RUNNER, reference

SEED = 30401


def prepare(names, tls_bases=None):
    # Order comes from the test fixture, not the loader under test.
    modules = [(ELFFile(io.BytesIO((BUILD / name).read_bytes())), BIAS + 0x800000 * index)
               for index, name in enumerate(names)]
    segments, pointers, bindings = [], [], []
    definitions = {}
    for index, (elf, bias) in enumerate(modules):
        for ph in elf.iter_segments():
            if ph["p_type"] == "PT_LOAD":
                segments.append((bias + ph["p_vaddr"], ph["p_memsz"], ph.data(), ph["p_flags"]))
        for symbol in elf.get_section_by_name(".dynsym").iter_symbols():
            if symbol["st_shndx"] != "SHN_UNDEF":
                if symbol.name in definitions:
                    raise AssertionError("unexpected duplicate definition")
                base = tls_bases[index] if symbol["st_info"]["type"] == "STT_TLS" else bias
                definitions[symbol.name] = (index, base + symbol["st_value"])
    for owner, (elf, bias) in enumerate(modules):
        for name in (".rela.dyn", ".rela.plt"):
            section = elf.get_section_by_name(name)
            if section is None:
                continue
            symbols = elf.get_section(section["sh_link"])
            for r in section.iter_relocations():
                kind = r["r_info_type"]
                if kind == 1027 and r["r_info_sym"] == 0:
                    pointers.append((bias + r["r_offset"], bias + r["r_addend"]))
                    continue
                if kind not in (257, 1025, 1026, 1030, 1031):
                    raise AssertionError("unexpected relocation")
                symbol = symbols.get_symbol(r["r_info_sym"]).name
                provider, target = definitions[symbol] if symbol else (owner, tls_bases[owner])
                target += r["r_addend"]
                slot = bias + r["r_offset"]
                if kind == 1031:
                    pointers += [(slot, 0x19000), (slot + 8, target - 0x80000)]
                elif kind == 1030:
                    pointers.append((slot, target - 0x80000))
                else:
                    pointers.append((slot, target))
                bindings.append(dict(owner=owner, provider=provider, name=symbol, kind=kind, slot=slot, address=target))
    return segments, pointers, bindings, definitions


def main():
    rng = random.Random(SEED)
    cases = [0, 1, 5, 0xffffffff, 1 << 63, 2**64 - 1] + [rng.getrandbits(64) for _ in range(58)]
    graph = ["libconsumer.so", "libprovider.so"]
    runs = 0
    for names, functions in ((graph, ["chain", "indirect"]), (["libfacade.so", *graph], ["combined"])):
        segments, pointers, bindings, definitions = prepare(names)
        for name in functions:
            for value in cases:
                expected = reference(segments, pointers, definitions[name][1], [value], b"")
                output = subprocess.check_output([RUNNER, BUILD / names[0], "--lib-dir", BUILD,
                                                  "--symbol", name, "--stack", "--module-data", hex(value)],
                                                 timeout=5)
                actual = json.loads(output)
                actual["x"] = [int(x, 16) for x in actual["x"]]
                if actual["bindings"] != bindings or [m["soname"] for m in actual["modules"]] != names:
                    raise AssertionError((name, "binding mismatch"))
                for field, result in expected.items():
                    if actual[field] != result:
                        raise AssertionError((name, hex(value), field, SEED))
                runs += 1
    print(f"PASS: {runs} linked ARM64 calls vs pyelftools + Unicorn, seed={SEED}")


if __name__ == "__main__":
    main()
