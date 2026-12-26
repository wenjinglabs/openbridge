"""Exercise the local NDK link fixtures without additional Python packages."""
import json
import struct
import subprocess
import tempfile
from pathlib import Path

from elf_checks import BUILD, run


def check(ok, message):
    if not ok:
        raise AssertionError(message)


def replace(binary, old, new):
    old, new = old.encode() + b"\0", new.encode() + b"\0"
    check(len(new) <= len(old) and old in binary, "unexpected fixture strings")
    return binary.replace(old, new.ljust(len(old), b"\0"))


def tag_offset(binary, tag):
    ph, = struct.unpack_from("<Q", binary, 32)
    count, = struct.unpack_from("<H", binary, 56)
    for i in range(count):
        hdr = struct.unpack_from("<IIQQQQQQ", binary, ph + i * 56)
        if hdr[0] == 2:
            for at in range(hdr[2], hdr[2] + hdr[5], 16):
                if struct.unpack_from("<Q", binary, at)[0] == tag:
                    return at
    raise AssertionError("missing test fixture tag")


def main(directory):
    consumer = BUILD / "libconsumer.so"
    facade = BUILD / "libfacade.so"
    source = consumer.read_bytes()
    original = (BUILD / "libprovider.so").read_bytes()
    provider = directory / "libprovider.so"
    probe = directory / "probe.so"
    second = directory / "libconsumer.so"
    checks = 0

    def reject(path, reason):
        nonlocal checks
        result = run(path, "--lib-dir", directory, "--exports", rc=4)
        check(reason in result["error"], (reason, result))
        checks += 1

    check("--lib-dir" in run(consumer, "--exports", rc=4)["error"], "implicit search allowed")
    reject(consumer, "missing dependency")
    provider.write_bytes(replace(original, "libprovider.so", "libother.so"))
    reject(consumer, "SONAME mismatch")
    provider.write_bytes(replace(original, "increment", "unrelated"))
    reject(consumer, "unresolved symbol: increment")
    subprocess.run([BUILD / "ob-test.exe", "--link", BUILD, directory], check=True, timeout=10)
    # A decode error must point at the dependency, not the calling module.
    bad_text = bytearray(original)
    ph, = struct.unpack_from("<Q", bad_text, 32)
    count, = struct.unpack_from("<H", bad_text, 56)
    for i in range(count):
        hdr = struct.unpack_from("<IIQQQQQQ", bad_text, ph + i * 56)
        if hdr[0] == 1 and hdr[1] == 5:
            struct.pack_into("<I", bad_text, hdr[2], 0xffffffff)
            break
    provider.write_bytes(bad_text)
    err = subprocess.run([BUILD / "ob-func.exe", consumer, "--lib-dir", directory, "--symbol", "chain"],
                         capture_output=True, timeout=5)
    detail = json.loads(err.stderr)
    check(err.returncode == 2 and detail["module"] == "libprovider.so" and detail["offset"] == 0,
          "decode error source")
    provider.write_bytes(original)
    second.write_bytes(replace(source, "libprovider.so", "libfacade.so"))
    reject(facade, "dependency cycle")

    # Turn the fixture's SONAME into a second NEEDED, with a second provider.
    ambiguous = bytearray(source)
    struct.pack_into("<Q", ambiguous, tag_offset(source, 14), 1)
    probe.write_bytes(ambiguous)
    second.write_bytes(replace(original, "libprovider.so", "libconsumer.so"))
    reject(probe, "ambiguous symbol")
    probe.write_bytes(replace(source, "libprovider.so", "../libbad.so"))
    reject(probe, "invalid dependency name")
    probe.write_bytes(replace(source, "libprovider.so", "libbad/test.so"))
    reject(probe, "invalid dependency name")
    for tag, value, message in [(20, 17, "PLT requires RELA"), (2, 25, "invalid RELA size"),
                                (3, 0, "invalid PLT GOT"),
                                (23, 0xdead0000, "not file-backed")]:
        buf = bytearray(source)
        struct.pack_into("<Q", buf, tag_offset(source, tag) + 8, value)
        probe.write_bytes(buf)
        reject(probe, message)

    info = run(consumer, "--lib-dir", BUILD, "--exports")
    check([m["soname"] for m in info["modules"]] == ["libconsumer.so", "libprovider.so"], "module order")
    check({b["kind"] for b in info["bindings"]} == {257, 1025, 1026}, "relocations")
    check(run(consumer, "--lib-dir", BUILD, "--symbol", "bump", rc=4)["stage"] == "elf", "root visibility")
    for library, name, result in [(consumer, "chain", 15), (consumer, "indirect", 13), (facade, "combined", 18)]:
        out = run(library, "--lib-dir", BUILD, "--symbol", name, "--repeat", "3", "5")
        check(int(out["x"][0], 16) == result and out["sp"] == 0x44000, name)
        check(len(out["modules"]) == (3 if library == facade else 2), "duplicate module")
        exhausted = run(library, "--lib-dir", BUILD, "--symbol", name, "--budget", str(out["steps"] - 1), "5", rc=3)
        check(exhausted["status"] == "instruction budget exhausted" and
              exhausted["steps"] == out["steps"] - 1, "cross-module budget")
    print(f"PASS: {checks + 2} link rejections, PLT, callback, shared dependency and global budgets")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        main(Path(folder))
