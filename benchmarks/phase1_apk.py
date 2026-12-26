"""Verify and compare two already provisioned, dedicated OpenBridge test AVDs."""
import argparse
import json
from pathlib import Path

from measure import BUILD, CASES, SAMPLES, require, run, verify, shell
from phase1 import sha


def measure(opts):
    require(opts.previous_serial != opts.candidate_serial, "use two different test AVDs")
    guests = {"previous": ["adb", "-s", opts.previous_serial, "shell"],
              "candidate": ["adb", "-s", opts.candidate_serial, "shell"]}
    apks = {abi: sha(BUILD/(abi+".apk")) for abi in ("arm", "x64")}
    hashes = {k: sha(getattr(opts, k)) for k in guests}
    info = {k: verify("openbridge", d, apks) for k, d in guests.items()}
    for key, d in guests.items():
        require(info[key]["sha256"] == hashes[key], "wrong plugin on " + key)
        info[key]["build"] = shell(d, "getprop ro.build.version.incremental")
        info[key]["abi"] = shell(d, "getprop ro.product.cpu.abi")
        require(info[key]["abi"] == "x86_64", "use x86_64 AOSP")
    for field in ("api", "cpus", "build"):
        require(info["previous"][field] == info["candidate"][field], "mismatched "+field)

    report = dict(format=1, environment="installed-apk", guests=info, apk_sha256=apks,
                  calls={k:v[0] for k,v in CASES.items()}, warmups=6, samples=SAMPLES, rounds=[])
    labels = [("previous", "arm"), ("previous", "x64"), ("candidate", "arm"), ("candidate", "x64")]
    # Four balanced orders. Over 20 rounds each slot also sees all five offsets.
    order = (0, 1, 3, 2)
    seen = {key: set() for key in guests}
    for r in range(opts.rounds):
        offset = r % len(CASES)
        runs = {}
        for pos in order:
            key, abi = labels[(pos+r)%4]
            label = key if abi == "arm" else key+"_native"
            runs[label] = run(guests[key], "openbridge", abi, offset, seen[key])
            require(runs[label]["mapped"] == (["openbridge"] if abi == "arm" else []),
                    "unexpected translation library in " + label)
        report["rounds"].append(dict(offset=offset, runs=runs))
        print(f"APK round {r+1}/{opts.rounds}", flush=True)
    for key, d in guests.items():
        require(verify("openbridge", d, apks)["sha256"] == hashes[key], "plugin changed")
    opts.output.parent.mkdir(exist_ok=True, parents=True)
    opts.output.write_text(json.dumps(report, indent=2)+"\n", encoding="utf-8")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    for label in ("previous", "candidate"):
        ap.add_argument("--"+label+"-serial", required=True)
        ap.add_argument("--"+label, type=Path, required=True)
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--output", type=Path, default=BUILD/"phase1-apk.json")
    options = ap.parse_args()
    require(1 <= options.rounds <= 100, "invalid trial count")
    measure(options)
