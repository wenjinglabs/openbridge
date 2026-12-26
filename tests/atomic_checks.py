"""Verify the specific weak object probe used by the NDK outlined atomics runtime."""
from pathlib import Path
import struct
import subprocess
import tempfile

from elf_checks import BUILD, run
from init_checks import va_offset
from link_checks import check, tag_offset

LIB = BUILD / "libatomic_default.so"


def main(case):
    subprocess.run([BUILD / "ob-test.exe", "--atomic", BUILD], check=True, timeout=40)
    original = LIB.read_bytes()

    def tag(number):
        return struct.unpack_from("<Q", original, tag_offset(original, number) + 8)[0]

    def locate(number):
        return va_offset(original, tag(number))

    symbols, strings, versions, rela, plt = map(locate, (6, 5, 0x6ffffff0, 7, 23))
    bindings = run(LIB, "--exports")["bindings"]
    by_name = {b["name"]: b for b in bindings}
    weak = by_name["memfd_create"]
    check(weak["weak"] and weak["kind"] == 1025 and weak["provider"] is None and weak["address"] == 0,
          "guest probe should resolve to null")
    for name in ("getauxval", "__system_property_get", "strncmp"):
        record = by_name[name]
        check(record["library"] == "libc.so" and record["version"] == "LIBC" and record["address"],
              "expected versioned runtime service")

    def find(table, length, name):
        for pos in range(table, table + length, 24):
            index = struct.unpack_from("<I", original, pos + 12)[0]
            string = struct.unpack_from("<I", original, symbols + index * 24)[0]
            if original.startswith(name.encode() + b"\0", strings + string):
                return pos, index
        raise AssertionError(f"missing fixture symbol {name}")

    slot, probe = find(rela, tag(8), "memfd_create")
    other, aux = find(plt, tag(2), "getauxval")
    sym = symbols + 24 * probe
    version = struct.unpack_from("<H", original, versions + aux * 2)[0]
    check(version >= 2 and original[sym + 4] == 0x20, "unexpected NDK fixture")
    fields = [
        (sym + 4, "B", 0), (sym + 4, "B", 0x10), (sym + 4, "B", 0x11), (sym + 4, "B", 0x12),
        (sym + 4, "B", 0x21), (sym + 4, "B", 0x22), (sym + 5, "B", 2), (sym + 5, "B", 3),
        (sym + 8, "Q", 1), (sym + 16, "Q", 1), (versions + 2 * probe, "H", version),
        (slot + 8, "I", 257), (slot + 16, "Q", 1), (other + 12, "I", probe),
        (versions + 2 * aux, "H", 1), (versions + 2 * aux, "H", 0x8000 | version)
    ]
    for pos, fmt, value in fields:
        changed = bytearray(original)
        struct.pack_into("<" + fmt, changed, pos, value)
        case.write_bytes(changed)
        run(case, "--exports", rc=4)
    print(f"PASS: NDK atomic libc bindings, null weak GLOB_DAT and {len(fields)} rejected variants")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(tmp) / LIB.name)
