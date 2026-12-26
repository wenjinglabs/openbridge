"""TLS layouts, input rejection and opt-in control of live guest bytes."""
import struct
import subprocess
import tempfile
from pathlib import Path

from elf_checks import BUILD, run
from init_checks import va_offset
from link_checks import check, tag_offset

ROOT = BUILD / "libtls_root.so"
CALL = ["--lib-dir", BUILD, "--symbol", "tls_step", "--arg", "ptr:data", "--arg", "u64:5",
        "--data", BUILD / "values.bin", "--returns", "u64"]
LIST = ["--lib-dir", BUILD, "--exports"]


def main(probe):
    subprocess.run([BUILD / "ob-test.exe", "--tls", BUILD], check=True, timeout=20)
    for path, kind in [(ROOT, 1031), (BUILD / "libtls_ie.so", 1030)]:
        info = run(path, *LIST, "--budget", "0")
        root, base = [item["tls"] for item in info["modules"]]
        check(base["base"] % 64 == 0 and base["base"] >= root["base"] + root["size"], "alignment")
        check(root["file_size"] == 8 and root["size"] == 16 and base["size"] == 16, "layout")
        bound = [b for b in info["bindings"] if b["owner"] == 0 and b["kind"] == kind]
        check({b["name"] for b in bound} == {"last", "credit", "balance"}, "TLS symbols")
        out = run(path, *CALL, "--repeat", "3")
        check(out["call"]["value"] == "34" and "tls_data" not in out and "tp" not in out, "TLS repeat")
        out = run(path, *CALL, "--set-tls", "1:balance=6400000000000000", "--tls-data")
        check(out["call"]["value"] == "125" and out["data_hex"] == struct.pack("<QI", 126, 3).hex(), "TLS set")
        check(out["tls_data"][1]["hex"] == struct.pack("<QQ", 105, 1).hex()
              and out["final_tls_data"][1]["hex"] == struct.pack("<QQ", 106, 1).hex(), "TLS cleanup")
        check(out["tls_data"][0]["hex"] == struct.pack("<QQ", 21, 125).hex(), "TLS state")

    for spec in ("0:credit=00", "1:last=0000000000000000", "2:balance=0000000000000000",
                 "0:nonexistent=02", "0:tls_step=00", "missing", "0:=11", "0:credit"):
        run(ROOT, *CALL, "--set-tls", spec, rc=4)
    write = ["--set-tls", "0:credit=0100000000000000"]
    run(ROOT, *CALL, *write, *write, rc=4)
    run(ROOT, *LIST, *write, rc=4)

    src = ROOT.read_bytes()
    ph, = struct.unpack_from("<Q", src, 32)
    count, = struct.unpack_from("<H", src, 56)
    headers = {i: struct.unpack_from("<IIQQQQQQ", src, i) for i in range(ph, ph + 56 * count, 56)}
    tls = next(i for i, h in headers.items() if h[0] == 7)
    spare = next(i for i, h in headers.items() if h[0] == 0x6474e551)
    data = next(h for h in headers.values() if h[0] == 1 and h[1] == 6)

    def value(k):
        return struct.unpack_from("<Q", src, tag_offset(src, k) + 8)[0]

    start = va_offset(src, value(7))
    desc = [i for i in range(start, start + value(8), 24) if struct.unpack_from("<I", src, i + 8)[0] == 1031]
    slot, = struct.unpack_from("<Q", src, desc[0])
    symbols = va_offset(src, value(6))
    defined = symbols + 24 * struct.unpack_from("<I", src, desc[1] + 12)[0]
    bad_fields = [
        (tls, "I", 0), (tls + 4, "I", 5), (tls + 8, "Q", headers[tls][2] + 8),
        (tls + 16, "Q", 0), (tls + 32, "Q", 17), (tls + 40, "Q", 0),
        (tls + 40, "Q", 65537), (tls + 48, "Q", 3), (tls + 48, "Q", 131072),
        (defined + 8, "Q", 16), (defined + 16, "Q", 17),
        (desc[0] + 8, "I", 1025), (desc[0] + 12, "I", 2),
        (desc[0] + 16, "Q", 8), (desc[0] + 16, "Q", 2**64 - 1),
        (desc[0], "Q", data[3] + data[6] - 8), (desc[1], "Q", slot + 8),
        (desc[0] + 8, "I", 1028),
    ]
    for off, fmt, val in bad_fields:
        bad = bytearray(src)
        struct.pack_into("<" + fmt, bad, off, val)
        probe.write_bytes(bad)
        run(probe, *LIST, rc=4)
    bad = bytearray(src)
    bad[spare:spare+56] = src[tls:tls+56]
    probe.write_bytes(bad)
    check("duplicate PT_TLS" in run(probe, *LIST, rc=4)["error"], "duplicate TLS")
    stripped = bytearray(src)
    stripped[40:48] = bytes(8)
    stripped[58:64] = bytes(6)
    probe.write_bytes(stripped)
    check(run(probe, *CALL)["call"]["value"] == "34", "unnecessary dependency on section headers")
    print(f"PASS: {len(bad_fields)+1} TLS loader rejections, TLS control, sectionless and repeat")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        main(Path(directory) / "probe.so")
