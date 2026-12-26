"""Normal NDK linkage, versioned libc import policy and C runtime behavior."""
import struct
import subprocess
import tempfile
from pathlib import Path

from elf_checks import BUILD, run
from init_checks import va_offset
from link_checks import check, replace, tag_offset

LIB = BUILD / "libcrt.so"
VERSYM, VERNEED, VERNEEDNUM = 0x6ffffff0, 0x6ffffffe, 0x6fffffff


def main(probe):
    subprocess.run([BUILD / "ob-test.exe", "--runtime", BUILD], check=True, timeout=20)
    info = run(LIB, "--exports")
    names = {"__cxa_atexit", "__cxa_finalize", "__register_atfork", "memcpy", "memmove",
             "memset", "memcmp", "strlen", "strnlen", "memchr"}
    bindings = info["bindings"]
    check(len(info["modules"]) == 1 and {s["name"] for s in bindings} == names, "missing binding")
    check(all(s["library"] == "libc.so" and s["version"] == "LIBC" and s["provider"] is None
              and 0x1c000 <= s["address"] < 0x1c100 and not s["address"] % 4
              for s in bindings), "invalid runtime metadata")
    (probe.parent / "libc.so").write_bytes(b"never load a shadow library")
    (probe.parent / "libdl.so").write_bytes(b"never load a shadow library")
    args = ["--symbol", "start_trace", "--arg", "ptr:data", "--data", BUILD / "values.bin", "--returns", "i32"]
    result = run(LIB, "--lib-dir", probe.parent, *args, "--repeat", "5")
    check(result["data_hex"].startswith("020301") and result["fini_steps"] > 0, "LIFO cleanup")

    src = LIB.read_bytes()

    def offset(tag):
        return va_offset(src, struct.unpack_from("<Q", src, tag_offset(src, tag) + 8)[0])

    need, indexes, symbols, strings = map(offset, (VERNEED, VERSYM, 6, 5))
    aux = need + struct.unpack_from("<I", src, need + 8)[0]
    defined = indexes + 2 * (1 + len(names))
    fields = [
        (tag_offset(src, VERNEEDNUM)+8, "Q", 0), (tag_offset(src, VERNEEDNUM)+8, "Q", 2),
        (tag_offset(src, VERNEED)+8, "Q", 1), (tag_offset(src, VERSYM)+8, "Q", 0xfffffffffffffff0),
        (need, "H", 0), (need+2, "H", 0), (need+2, "H", 0xffff),
        (need+4, "I", src.index(b"libcrt.so\0", strings) - strings),
        (need+4, "I", src.index(b"libdl.so\0", strings) - strings),
        (need+8, "I", 4), (need+8, "I", 0xfffffffc), (need+12, "I", 32),
        (aux, "I", 0), (aux+4, "H", 1), (aux+6, "H", 1), (aux+6, "H", 0x8002),
        (aux+8, "I", 0xffffffff), (aux+12, "I", 16), (indexes, "H", 2),
        (indexes+2, "H", 1), (indexes+2, "H", 3), (indexes+2, "H", 0x8002),
        (defined, "H", 2), (symbols+24+4, "B", 0x11)
    ]
    for pos, kind, value in fields:
        bad = bytearray(src)
        struct.pack_into("<" + kind, bad, pos, value)
        probe.write_bytes(bad)
        run(probe, "--exports", rc=4)
    probe.write_bytes(replace(src, "memcpy", "absent"))
    check("unsupported import" in run(probe, "--exports", rc=4)["error"], "unknown symbol")
    probe.write_bytes(replace(src, "libcrt.so", "libc.so"))
    check("reserved system SONAME" in run(probe, "--exports", rc=4)["error"], "system shadow")
    stripped = bytearray(src)
    stripped[40:48], stripped[58:64] = bytes(8), bytes(6)
    probe.write_bytes(stripped)
    check(run(probe, *args)["data_hex"] == result["data_hex"], "stripped ELF")
    print(f"PASS: {len(names)} versioned imports, {len(fields)+2} rejected layouts/bindings, stripped NDK library")


def math_versions(probe):
    path = BUILD / "libmathcases.so"
    info = run(path, "--exports")
    bindings = info["bindings"]
    maths = [b for b in bindings if b["library"] == "libm.so" or b["name"] == "ldexp"]
    check(len(maths) == len({b["address"] for b in maths}) == 108, "missing math imports")
    check(all(b["version"] == "LIBC" and b["provider"] is None and
              b["library"] == ("libc.so" if b["name"] == "ldexp" else "libm.so") for b in maths),
          "math provider")
    src = path.read_bytes()
    table = va_offset(src, struct.unpack_from("<Q", src, tag_offset(src, VERNEED) + 8)[0])
    second = struct.unpack_from("<I", src, table+12)[0]
    first_aux = struct.unpack_from("<I", src, table+8)[0]
    last_aux = second + struct.unpack_from("<I", src, table+second+8)[0]
    check((second, first_aux, last_aux) == (16, 32, 48), "unexpected lld fixture")
    # Rewrite the grouped records as two interleaved header/auxiliary pairs.
    mixed = bytearray(src)
    mixed[table+16:table+48] = src[table+32:table+48] + src[table+16:table+32]
    struct.pack_into("<II", mixed, table+8, 16, 32)
    struct.pack_into("<I", mixed, table+40, 16)
    probe.write_bytes(mixed)
    check(run(probe, "--exports")["bindings"] == bindings, "interleaved version layout changed imports")
    fields = [(8, 16), (8, 20), (8, 28), (8, 48), (12, 4), (12, 12), (12, 20),
              (12, 32), (12, 0xfffffffc), (24, 16), (24, 20), (24, 0xfffffffc), (28, 16)]
    for position, value in fields:
        bad = bytearray(src)
        struct.pack_into("<I", bad, table + position, value)
        probe.write_bytes(bad)
        run(probe, "--exports", rc=4)
    (probe.parent / "libm.so").write_bytes(b"unused shadow")
    probe.write_bytes(src)
    check(run(probe, "--lib-dir", probe.parent, "--exports")["bindings"] == bindings, "host shadow")
    probe.write_bytes(replace(src, "libmathcases.so", "libm.so"))
    check("reserved system SONAME" in run(probe, "--exports", rc=4)["error"], "guest libm shadow")
    print(f"PASS: 108 versioned math imports, grouped and interleaved VERNEED, {len(fields)+1} rejections")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        main(Path(folder) / "libcase.so")
        math_versions(Path(folder) / "libcase.so")
