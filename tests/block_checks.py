"""Exercise the public budget and block-size controls including a full ELF RX segment."""
import json
import subprocess
import tempfile
from pathlib import Path

BUILD = Path(__file__).resolve().parents[1] / "build"


def run(library, *args, status=0):
    proc = subprocess.run([BUILD / "ob-func.exe", library, *map(str, args)], capture_output=True, timeout=8)
    if proc.returncode != status:
        raise AssertionError((library, args, proc.returncode, proc.stderr[:200]))
    return json.loads(proc.stdout or proc.stderr)


def check():
    large = BUILD / "liblarge.so"
    args = ["--symbol", "large_add", 1]
    for size in (1, 7, 16, 64):
        result = run(large, "--jit-block-size", size, *args)
        if result["steps"] != 16384 or int(result["x"][0], 16) != 16384:
            raise AssertionError(("wrong result", size))
        if result["jit_blocks"] != (16384 + size - 1) // size or result["jit_block_size"] != size:
            raise AssertionError(("block count", size))
        if result["decoded_bytes"] > 16 * 16384 or result["instruction_bytes"] != 16:
            raise AssertionError("unexpected increase in IR size")
        for n in (0, 1, 31, 63, 64, 65, 16381, 16382, 16383):
            out = run(large, "--jit-block-size", size, "--budget", n, *args, status=3)
            if (out["status"] != "instruction budget exhausted" or out["steps"] != n or
                    out["pc"] != out["entry"] + 4 * n or int(out["x"][0], 16) != 1 + n):
                raise AssertionError(("precise fault PC", size, n))
    for n in (0, 65, 2**32 + 1):
        run(large, "--jit-block-size", n, *args, status=1)
    above = run(BUILD / "liboversize.so", *args)
    if above["paging"]["compiles"] != 4 or above["steps"] != 16384 or int(above["x"][0], 16) != 16384:
        raise AssertionError("segmented execution of the first 64 KiB")
    paged = BUILD / "libpaged.so"
    for size in (1, 16, 64):
        for limit in (0, 8192, 8388608):
            opts = ["--jit-cache-bytes", limit, "--jit-block-size", size, "--repeat", 2]
            result = run(paged, *opts, "--symbol", "paged_loop", 5)
            stats = result["paging"]
            if int(result["x"][0], 16) != 15 or result["steps"] != 29 or not (
                    stats["resident_bytes"] <= stats["peak_bytes"] <= limit):
                raise AssertionError(("loop or cache", stats))
            if (limit == 8192 and not stats["evictions"]) or (not limit and stats["cached_chunks"]):
                raise AssertionError(("unexpected retention", stats))
            if limit == 8388608 and (stats["compiles"] != 2 or stats["cached_chunks"] != 2):
                raise AssertionError(("unnecessary compilation", stats))
        for budget in range(7):
            interrupted = run(paged, "--symbol", "paged_add", "--jit-block-size", size, "--budget", budget,
                              5, status=3)
            if interrupted["steps"] != budget or interrupted["status"] != "instruction budget exhausted":
                raise AssertionError(("cross-page interruption", budget))
    trap = run(paged, "--symbol", "paged_bad", status=3)
    if trap["status"] != "undefined instruction" or trap["pc"] != trap["entry"] or trap["steps"] != 1:
        raise AssertionError("unknown instruction was not trapped at its PC")
    with tempfile.TemporaryDirectory() as tmp:
        raw = Path(tmp) / "code.bin"
        raw.write_bytes(bytes.fromhex("00040091") * 8191 + bytes.fromhex("c0035fd6"))
        if run(raw, 1)["steps"] != 8192:
            raise AssertionError("raw code limit")
        raw.write_bytes(raw.read_bytes() + bytes.fromhex("c0035fd6"))
        run(raw, 1, status=1)
    print("PASS: block sizes, precise budgets, 32 KiB raw, 64 KiB eager and 1.69 MiB paged ELF")


if __name__ == "__main__":
    check()
