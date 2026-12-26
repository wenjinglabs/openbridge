"""ELF unload order, malformed tables, budget and guest-side failures."""
import json
import struct
import subprocess
import tempfile
from pathlib import Path

from elf_checks import BUILD, RUNNER, run
from init_checks import va_offset
from link_checks import check, tag_offset

ROOT = BUILD / "libfini_root.so"
CALL = ["--lib-dir", BUILD, "--symbol", "capture_trace", "--data", BUILD / "values.bin",
        "--arg", "ptr:data", "--arg", "u64:5", "--returns", "u64"]


def error(path, *options):
    p = subprocess.run([RUNNER, path, *CALL, *options], capture_output=True, timeout=5)
    check(p.returncode == 7 and not p.stdout, (p.returncode, p.stderr))
    detail = json.loads(p.stderr)
    check(detail["stage"] == "fini", detail)
    return detail


def main(probe):
    listing = ["--lib-dir", BUILD, "--exports", "--budget", "0"]
    info = run(ROOT, *listing)
    plan = info["destructors"]
    check([h["module"] for h in plan] == [0, 0, 1, 2, 2, 2], "destructor order")
    check([i for i, h in enumerate(plan) if h["kind"] == "DT_FINI"] == [1, 5], "DT_FINI order")
    check(plan[3]["slot"] == plan[4]["slot"] + 8, "array order")
    out = run(ROOT, *CALL, "--repeat", "3", "--module-data")
    trace = ((0o123456 + 5) << 18) | 0o654321
    check(out["closed"] and out["call"]["value"] == "42803" and out["hot_runs"] == 2, "repeat")
    check(out["data_hex"] == struct.pack("<QI", trace, 3).hex(), "guest buffer")
    check(out["module_data"] != out["final_module_data"], "missing cleanup writes")
    cost, total = out["fini_steps"], out["steps"]
    check(0 < cost < total - out["init_steps"], "budget")
    exact = run(ROOT, *CALL, "--budget", str(total))
    check(exact["data_hex"] == out["data_hex"] and "final_module_data" not in exact, "exact budget")
    stopped = run(ROOT, *CALL, "--budget", str(total - cost - 1), rc=3)
    check(not stopped["closed"] and not stopped["fini_steps"], "export fault masked by close")
    for steps, index in [(0, 0), (cost - 1, 5)]:
        detail = error(ROOT, "--budget", str(total - cost + steps))
        check(detail["steps"] == steps and detail["index"] == index and "budget" in detail["error"]
              and detail["entry"] == plan[index]["address"], detail)
    detail = error(ROOT, "--readonly")
    check(detail["index"] == 5 and detail["module"] == 2 and detail["address"] == 0x20000
          and "invalid write" in detail["error"], detail)

    src = ROOT.read_bytes()
    stripped = bytearray(src)
    stripped[40:48] = bytes(8)
    stripped[58:64] = bytes(6)
    probe.write_bytes(stripped)
    check(run(probe, *CALL)["data_hex"] == out["data_hex"], "sectionless cleanup")

    def tag(k):
        return tag_offset(src, k)

    def value(k):
        return struct.unpack_from("<Q", src, tag(k) + 8)[0]

    start = va_offset(src, value(7))
    rela = next(p for p in range(start, start + value(8), 24)
                if struct.unpack_from("<Q", src, p)[0] == value(26))
    invalid = [
        (tag(13) + 8, value(13) + 1), (tag(13) + 8, value(26)), (tag(13) + 8, 2**64 - 1),
        (tag(26) + 8, value(26) + 1), (tag(26) + 8, 2**64 - 8),
        (tag(28) + 8, 7), (tag(28) + 8, 257 * 8), (tag(28), 13),
        (rela + 16, value(26)), (rela + 16, value(13) + 1),
    ]
    for off, replacement in invalid:
        bad = bytearray(src)
        struct.pack_into("<Q", bad, off, replacement)
        probe.write_bytes(bad)
        run(probe, *listing, rc=4)
    for k in (26, 28):
        bad = bytearray(src)
        bad[tag(k):tag(0)] = src[tag(k)+16:tag(0)+16]
        probe.write_bytes(bad)
        check("missing dynamic tag" in run(probe, *listing, rc=4)["error"], "unpaired fini tags")

    first = va_offset(src, plan[0]["address"] - info["bias"])
    for words, reason in [([0], "undefined"), ([0x14000000], "budget"), ([0xd2800013, 0xd65f03c0], "X19")]:
        bad = bytearray(src)
        struct.pack_into(f"<{len(words)}I", bad, first, *words)
        probe.write_bytes(bad)
        check(run(probe, *listing)["destructors"] == plan, "listing ran guest code")
        detail = error(probe, "--budget", str(total))
        check(detail["index"] == 0 and detail["module"] == 0 and reason in detail["error"], detail)
    print(f"PASS: {len(invalid)+2} malformed destructor tables, sectionless, order, budget and faults")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        main(Path(folder) / "test.so")
