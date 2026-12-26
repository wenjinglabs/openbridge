"""Loader boundary tests using only Python's standard library and our NDK fixture."""
import json
import struct
import subprocess
import tempfile
from pathlib import Path

BUILD = Path(__file__).resolve().parents[1] / "build"
RUNNER = BUILD / "ob-func.exe"


def run(path, *args, rc=0):
    p = subprocess.run([RUNNER, path, *args], capture_output=True, timeout=5)
    if p.returncode != rc:
        raise AssertionError((args, p.returncode, p.stdout[:200], p.stderr[:200]))
    result = json.loads(p.stderr if rc == 4 else p.stdout)
    if rc == 4 and result["stage"] != "elf":
        raise AssertionError(result)
    return result


def main(path):
    image = (BUILD / "libob.so").read_bytes()
    ph, = struct.unpack_from("<Q", image, 32)
    count, = struct.unpack_from("<H", image, 56)
    headers = {ph + 56*i: struct.unpack_from("<IIQQQQQQ", image, ph + 56*i) for i in range(count)}
    loads = {p: h for p, h in headers.items() if h[0] == 1}
    rx = next(p for p, h in loads.items() if h[1] == 5)
    dyn = next(h for h in headers.values() if h[0] == 2)
    tags = {}
    for offset in range(dyn[2], dyn[2] + dyn[5], 16):
        tag, value = struct.unpack_from("<QQ", image, offset)
        tags[tag] = (offset, value)

    def at(addr):
        for h in loads.values():
            if h[3] <= addr < h[3] + h[5]:
                return addr - h[3] + h[2]
        raise AssertionError("fixture mapping missing")

    rela, sym, gnu = [at(tags[k][1]) for k in (7, 6, 0x6ffffef5)]
    original = run(BUILD / "libob.so", "--exports")
    stripped = bytearray(image)
    stripped[40:48] = bytes(8)
    stripped[58:64] = bytes(6)
    path.write_bytes(stripped)
    if run(path, "--exports") != original:
        raise AssertionError("sectionless lookup failed")
    if int(run(path, "--symbol", "accumulate_twice", "5")["x"][0], 16) != 24:
        raise AssertionError("sectionless execution failed")
    run(path, "--symbol", "not_exported", rc=4)
    for length in (0, 4, 63, ph + 1, loads[rx][2] + 4, dyn[2] + 1):
        path.write_bytes(image[:length])
        run(path, "--exports", rc=4)
    invalid = [
        ("wrong magic", 0, "I", 0), ("wrong ELF class", 4, "B", 1),
        ("wrong endian", 5, "B", 2), ("executable", 16, "H", 2), ("wrong machine", 18, "H", 62),
        ("phdr offset", 32, "Q", (1 << 64) - 16), ("phdr size", 54, "H", 32),
        ("too many segments", 56, "H", 65535), ("writable code", rx + 4, "I", 7),
        ("bad alignment", rx + 48, "Q", 7), ("segment overflow", rx + 16, "Q", (1 << 64) - 4),
        ("truncated segment", rx + 8, "Q", len(image)), ("memory smaller than file", rx + 40, "Q", 1),
        ("dynamic terminator", tags[0][0], "Q", 14), ("dependency", tags[14][0], "Q", 1),
        ("symbol address", sym + 24 + 8, "Q", 0), ("bad symbol size", tags[11][0]+8, "Q", 8),
        ("string offset", sym + 24, "I", 0xffffffff), ("string table address", tags[5][0]+8, "Q", 0xffffffffffffffff),
        ("bad bloom", gnu + 8, "I", 3), ("bad bucket count", gnu, "I", 0),
        ("wrong relocation", rela + 8, "Q", 1026), ("relocation into text", rela, "Q", (loads[rx][3]+7) & ~7),
        ("unmapped addend", rela + 16, "Q", 1 << 63), ("bad rela size", tags[8][0]+8, "Q", 23),
    ]
    for name, offset, fmt, value in invalid:
        buf = bytearray(image)
        struct.pack_into("<" + fmt, buf, offset, value)
        path.write_bytes(buf)
        try:
            run(path, "--exports", rc=4)
        except Exception as ex:
            raise AssertionError(name) from ex

    # The same function should fault on writes into RX and RELRO, preserving module bytes.
    entry = next(s["address"] for s in original["exports"] if s["name"] == "transform")
    relro = original["bias"] + struct.unpack_from("<Q", image, rela)[0]
    before = run(BUILD / "libob.so", "--symbol", "transform", "--module-data")["module_data"]
    for address in (entry, relro):
        out = run(BUILD / "libob.so", "--symbol", "transform", "--module-data", hex(address), "1", "4", rc=3)
        if out["status"] != "invalid write" or out["address"] != address or out["module_data"] != before:
            raise AssertionError("permission failure was not precise")
    print(f"PASS: sectionless DSO, {len(invalid) + 7} loader rejections and RX/RELRO protection")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(tmp) / "fixture.so")
