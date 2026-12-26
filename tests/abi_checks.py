"""Check CLI type boundaries and deliberate ABI violations with local fixtures."""
import json
import struct
import subprocess
import tempfile
from pathlib import Path

BUILD = Path(__file__).resolve().parents[1] / "build"
RUNNER = BUILD / "ob-func.exe"
LIB = BUILD / "libabi.so"


def run(*args, rc=0):
    r = subprocess.run([RUNNER, *args], capture_output=True, timeout=5)
    if r.returncode != rc:
        raise AssertionError((args, r.returncode, r.stderr[:200]))
    return json.loads(r.stderr if rc in (2, 5) else r.stdout)


def check(test, name):
    if not test:
        raise AssertionError(name)


def main(tmp):
    raw = tmp / "test.bin"
    raw.write_bytes(struct.pack("<I", 0xd65f03c0))  # ret
    for kind, lo, hi in [("i8", -128, 127), ("u8", 0, 255), ("i16", -32768, 32767),
                         ("u16", 0, 65535), ("i32", -(1 << 31), (1 << 31)-1), ("u32", 0, (1 << 32)-1),
                         ("i64", -(1 << 63), (1 << 63)-1), ("u64", 0, (1 << 64)-1)]:
        for value in [lo, hi]:
            out = run(raw, "--arg", f"{kind}:{value}", "--returns", kind)
            check(out["call"]["value"] == str(value), "lossless boundary")
        for value in [lo - 1, hi + 1]:
            run(raw, "--arg", f"{kind}:{value}", rc=5)
    check(run(raw, "--arg", "u64:0xff", "--returns", "i8")["call"]["value"] == "-1", "sign")
    for value in ("f16:1", "f32:1e99", "f32:0x100000000", "f64:1a", "f32:", "f32:.", "f64:nan",
                  "i32:", "pair64:2", "u128:0,-1", "ptr:0x90000", "ptr:data", "void:1"):
        run(raw, "--arg", value, rc=5)
    run(raw, "1", "--arg", "u64:1", rc=5)
    run(raw, "--returns", "i32", "--returns", "u32", rc=5)
    run(LIB, "--exports", "--returns", "void", rc=5)
    run(raw, "--data", BUILD / "values.bin", "--arg", "ptr:data+12", rc=5)
    run(raw, *(["--arg", "u8:0"] * 257), rc=5)
    for kind, number, text, bits in [
            ("f32", "1.25e1", "12.5", "0x41480000"),
            ("f32", "-0", "-0", "0x80000000"),
            ("f32", "0x7fc01234", "nan", "0x7fc01234"),
            ("f64", "0xfff0000000000000", "-inf", "0xfff0000000000000")]:
        out = run(raw, "--arg", f"{kind}:{number}", "--returns", kind)["call"]
        check((out["value"], out["bits"]) == (text, bits), "floating representation")
    fp = [LIB, "--symbol", "update", "--data", BUILD / "values.bin", "--arg", "ptr:data",
          "--arg", "f32:2", "--arg", "f32:3", "--returns", "f32"]
    out = run(*fp, "--readonly", rc=3)
    check(out["status"] == "invalid write" and "bits" not in out["call"] and
          out["data_hex"] == "010000000200000003000000", "FP read-only fault")
    out = run(LIB, "--symbol", "ratio", "--arg", "f64:1", "--arg", "f64:0", "--returns", "f64")
    check(out["call"]["bits"] == "0x7ff0000000000000" and out["call"]["value"] == "inf", "infinity")
    for word in (0x1ee22820, 0x3ce00800):  # FP16 FADD and reserved indexed Q extension
        raw.write_bytes(struct.pack("<II", word, 0xd65f03c0))
        check(run(raw, rc=2)["stage"] == "decode", "unsupported FP encoding")
    raw.write_bytes(struct.pack("<II", 0x3ce06800, 0xd65f03c0))
    check(run(raw, rc=3)["status"] == "invalid read", "indexed Q load from unmapped memory")
    indexed = run(raw, "--data", BUILD / "lanes.bin", "--vectors", "10000")
    check(indexed["v"][0] == "0x0f0e0d0c0b0a09080706050403020100", "indexed Q load")
    for word, register in [(0xd2800012, "X18"), (0xd2800013, "X19"), (0xd280001d, "X29"),
                           (0x1e604008, "D8"), (0xd10043ff, "SP")]:
        raw.write_bytes(struct.pack("<II", word, 0xd65f03c0))
        error = run(raw, "--returns", "void", rc=5)
        check(error["stage"] == "abi" and register in error["error"], "register preservation")
    eight = [part for i in range(1, 9) for part in ("--arg", f"u64:{i}")]
    split = run(LIB, "--symbol", "split11", *eight, "--arg", "u64:9", "--arg", "u64:10",
                "--arg", "u64:11", "--returns", "pair64", "--stack", "--repeat", "3")
    check(split["call"]["value"] == ["36", "30"], "dual return")
    check(bytes.fromhex(split["stack_hex"])[-32:] == struct.pack("<4Q", 9, 10, 11, 0), "stack order")
    ptr = [LIB, "--symbol", "write_last", "--data", BUILD / "values.bin", *eight,
           "--arg", "ptr:data+4", "--returns", "void"]
    changed = run(*ptr)
    check(changed["data_hex"] == "010000002400000000000000" and changed["call"]["value"] is None,
          "guest pointer store")
    for fail in (run(*ptr, "--readonly", rc=3), run(*ptr, "--budget", "0", rc=3)):
        check("value" not in fail["call"] and fail["data_hex"] == "010000000200000003000000", "fault path")
    result = run(BUILD / "libfacade.so", "--lib-dir", BUILD, "--symbol", "combined",
                 "--arg", "u64:5", "--returns", "u64")
    check(result["call"]["value"] == "18", "typed cross-module call")
    print("PASS: typed integer and FP boundaries, stack, pointer permissions, dual result and violations")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        main(Path(folder))
