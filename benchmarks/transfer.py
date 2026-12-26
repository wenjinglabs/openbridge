"""Measure JNI transfer size, direction and repeated borrowing in standalone ART."""
import argparse
import json
from pathlib import Path
import statistics as stats

from measure import BUILD, require
from phase1 import run_art

SIZES = (0, 1, 15, 16, 31, 32, 4095, 4096, 4097, 16383, 16384, 16385, 65536)
KINDS = ("chars", "utf", "text", "region", "read", "write", "repeat", "scan", "ascii")


def batch_size(kind, n):
    if n <= 32:
        return 2049
    if kind == "scan":
        return 9 if n <= 4097 else 1
    return 513 if n <= 4097 and kind != "utf" else 65


CALLS = {f"{kind}-{n}": batch_size(kind, n)
         for n in SIZES for kind in KINDS
         if n <= {"text":4097, "region":4097, "utf":4096}.get(kind, SIZES[-1])}


def parse(text, arm, count):
    data = {key: [] for key in CALLS}
    lines = text.splitlines()
    isa = 64 if arm else 86
    require(lines and lines[-1] == "DONE" and f"ISA {isa}" in lines and "BOUNDS OK" in lines,
            "no verified completion marker: " + text[-600:])
    for line in lines:
        if not line.startswith("B "):
            continue
        _, kind, size, calls, sample, elapsed = line.split()
        key = f"{kind}-{size}"
        require(int(calls) == CALLS[key] and int(sample) == len(data[key]) and int(elapsed) > 0,
                "bad timing batch: " + line)
        data[key].append(int(elapsed))
    require(all(len(row) == count for row in data.values()), "incomplete trial")
    return dict(isa=isa, boundaries=True, rejected="REJECT OK" in lines, batch_ns=data)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--serial", required=True)
    ap.add_argument("--previous", required=True, type=Path)
    ap.add_argument("--candidate", default=BUILD.parent/"build-art/libopenbridge.so", type=Path)
    ap.add_argument("--extra", action="append", default=[], type=Path)
    ap.add_argument("--output", default=BUILD/"transfer.json", type=Path)
    ap.add_argument("--rounds", type=int, default=12)
    ap.add_argument("--samples", type=int, default=7)
    ap.add_argument("--check-jni", action="store_true")
    args = ap.parse_args()
    args.profile = False
    require(1 <= args.rounds <= 100 and 1 <= args.samples <= 100, "invalid trial counts")
    root = BUILD/"transfer"
    files = {"standalone.dex": root/"classes.dex",
             "arm64-v8a/libobtransfer.so": root/"arm64-v8a/libobtransfer.so",
             "x86_64/libobtransfer.so": root/"x86_64/libobtransfer.so"}
    report = run_art(args, files, CALLS, 4, len(SIZES), "ob.Transfer", parse, " verify" if args.check_jni else "")
    for row in report["rounds"]:
        for label, trial in row["runs"].items():
            require(trial["rejected"] == (args.check_jni and label != "native"), "bad fault-test mode")
    args.output.write_text(json.dumps(report, separators=(",", ":"))+"\n", encoding="utf-8")
    labels = list(report["rounds"][0]["runs"])
    print("ns/call", *labels)
    for key, calls in CALLS.items():
        if key.split("-")[1] in ("16", "4096", "65536"):
            print(key, *(round(stats.median(stats.median(row["runs"][label]["batch_ns"][key])/calls
                                              for row in report["rounds"]), 2) for label in labels))
