"""Boundary and session checks for the NDK constructor fixtures."""
import json
import struct
import subprocess
import tempfile
from pathlib import Path

from elf_checks import BUILD, RUNNER, run
from link_checks import check, tag_offset

ROOT = BUILD / "libinit_root.so"
BASE = BUILD / "libinit_base.so"


def va_offset(data, va):
    ph, = struct.unpack_from("<Q", data, 32)
    count, = struct.unpack_from("<H", data, 56)
    for i in range(count):
        h = struct.unpack_from("<IIQQQQQQ", data, ph + i * 56)
        if h[0] == 1 and h[3] <= va < h[3] + h[5]:
            return h[2] + va - h[3]
    raise AssertionError("missing VA in fixture")


def error(path, *options):
    p = subprocess.run([RUNNER, path, "--lib-dir", BUILD, "--symbol", "next_trace", *options],
                       capture_output=True, timeout=5)
    check(p.returncode == 6 and not p.stdout, (p.returncode, p.stderr))
    detail = json.loads(p.stderr)
    check(detail["stage"] == "init", "missing stage")
    return detail


def main(probe):
    subprocess.run([BUILD / "ob-test.exe", "--init", BUILD], check=True, timeout=10)
    options = ["--lib-dir", BUILD, "--symbol", "next_trace", "--arg", "u64:5", "--returns", "u64"]
    info = run(ROOT, "--lib-dir", BUILD, "--exports", "--budget", "0")
    plan = info["constructors"]
    check([item["module"] for item in plan] == [2, 2, 2, 1, 0, 0], "constructor order")
    check([i for i, item in enumerate(plan) if item["kind"] == "DT_INIT"] == [0, 4], "DT_INIT order")
    check(plan[1]["slot"] + 8 == plan[2]["slot"], "array order")
    out = run(ROOT, *options, "--repeat", "3")
    check(out["call"]["value"] == "42803" and out["hot_runs"] == 2, "repeat snapshot")
    cost, total = out["init_steps"], out["steps"]
    check(cost > 0 and total > cost, "step accounting")
    check(run(ROOT, *options, "--budget", str(total))["call"]["value"] == "42803", "exact budget")
    stopped = run(ROOT, *options, "--budget", str(cost), rc=3)
    check(stopped["steps"] == cost and "value" not in stopped["call"], "no budget reset")
    for budget, index in [(0, 0), (cost - 1, 5)]:
        fault = error(ROOT, "--budget", str(budget))
        check(fault["steps"] == budget and fault["index"] == index and fault["entry"] == plan[index]["address"]
              and "budget" in fault["error"], "budget fault")
    check(int(run(BASE, "--symbol", "advance_trace", "0")["x"][0], 16) == 0o123,
          "isolated base")

    src = ROOT.read_bytes()
    stripped = bytearray(src)
    stripped[40:48] = bytes(8)
    stripped[58:64] = bytes(6)
    probe.write_bytes(stripped)
    check(run(probe, *options)["call"]["value"] == "42803", "sectionless constructors")

    def tag(k):
        return tag_offset(src, k)

    def value(k):
        return struct.unpack_from("<Q", src, tag(k) + 8)[0]

    rela = va_offset(src, value(7))
    check(struct.unpack_from("<Q", src, rela)[0] == value(25), "expected array relocation")
    invalid = [
        (tag(12) + 8, value(12) + 1), (tag(12) + 8, value(25)), (tag(12) + 8, 2**64 - 1),
        (tag(25) + 8, value(25) + 1), (tag(25) + 8, 2**64 - 8),
        (tag(27) + 8, 7), (tag(27) + 8, 257 * 8), (tag(27), 12),
        (rela + 16, value(25)), (rela + 16, value(12) + 1),
    ]
    for off, new_value in invalid:
        bad = bytearray(src)
        struct.pack_into("<Q", bad, off, new_value)
        probe.write_bytes(bad)
        run(probe, "--lib-dir", BUILD, "--exports", rc=4)
    for k in (25, 27):
        # Drop just one half of the pointer/length pair, preserving DT_NULL.
        bad = bytearray(src)
        bad[tag(k):tag(0)] = src[tag(k)+16:tag(0)+16]
        probe.write_bytes(bad)
        check("missing dynamic tag" in run(probe, "--lib-dir", BUILD, "--exports", rc=4)["error"],
              "incomplete constructor table")

    # Replace the last initializer with a bounded test failure. --exports
    # still lists its address without executing the modified guest code.
    last = va_offset(src, plan[-1]["address"] - info["bias"])
    for words, reason in [([0], "undefined"), ([0x14000000], "budget"),
                          ([0xd2800013, 0xd65f03c0], "X19"), ([0xf9400000], "invalid read")]:
        broken = bytearray(src)
        struct.pack_into(f"<{len(words)}I", broken, last, *words)
        probe.write_bytes(broken)
        check(run(probe, "--lib-dir", BUILD, "--exports")["constructors"] == plan, "listing executed code")
        failure = error(probe, "--budget", "256")
        check(failure["index"] == 5 and failure["module"] == 0 and reason in failure["error"], failure)
    print(f"PASS: {len(invalid)+2} malformed constructor tables, sectionless, listing, budget and faults")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        main(Path(folder) / "test.so")
