"""Run the same APK on three dedicated, already provisioned x86_64 guests."""
import argparse
import hashlib
import json
import re
import subprocess
from pathlib import Path

LIBS = dict(openbridge="libopenbridge.so", houdini="libhoudini.so", google="libndk_translation.so")
# Calls per batch and expected accumulated return, also checked inside the app.
CASES = dict(add=(65536, 1015825), mix=(2048, -1616978835), chars=(16384, 3358737),
             bytes=(1025, 261142), floats=(1025, 525842))
SAMPLES = 11
BUILD = Path(__file__).resolve().parents[1] / "build-bench"


def shell(device, command):
    output = subprocess.check_output([*device, command], timeout=60)
    return output.decode("utf-8", "replace").replace("\r", "").strip()


def require(ok, what):
    if not ok:
        raise ValueError(what)


def digest(device, path):
    h = shell(device, "sha256sum " + path).split()[0]
    require(re.fullmatch("[a-f0-9]{64}", h), "unreadable file")
    return h


def verify(name, device, hashes):
    lib = LIBS[name]
    require(shell(device, "getprop ro.dalvik.vm.native.bridge") == lib, name)
    for abi, expected in hashes.items():
        path = shell(device, "pm path dev.openbridge.bench." + abi).removeprefix("package:")
        require(re.fullmatch(r"/data/app/[\w~=+./-]+/base\.apk", path), "missing test APK")
        require(digest(device, path) == expected, "APK mismatch")
    return dict(library=lib, sha256=digest(device, "/system/lib64/" + lib),
                api=int(shell(device, "getprop ro.build.version.sdk")),
                cpus=int(shell(device, "nproc")))


def run(device, name, abi, offset, seen):
    text = shell(device, f"am instrument -w -r -e samples {SAMPLES} -e offset {offset} "
                         f"dev.openbridge.bench.{abi}/ob.Driver")
    lines = [s.strip() for s in text.splitlines() if s.strip()]
    require(lines[-2:] == ["DONE", "INSTRUMENTATION_CODE: -1"], "instrumentation failed")
    header = next(s.split() for s in lines if s.startswith("LOAD "))
    _, load, isa, ob, google, houdini, before, pid = header
    require((name, pid) not in seen, "reused PID")
    seen.add((name, pid))
    require(isa == ("64" if abi == "arm" else "86"), "wrong ABI")
    mapped = dict(openbridge=ob, google=google, houdini=houdini)
    if abi == "arm":
        require(mapped[name] == "true", "bridge missing from app maps")
    timings = {k: [] for k in CASES}
    for line in lines:
        if line.startswith("B "):
            _, k, sample, n, ns, result = line.split()
            require((int(n), int(result)) == CASES[k], k + " result")
            require(int(sample) == len(timings[k]) and int(ns) > 0, k + " sample")
            timings[k].append(int(ns))
    require(all(len(t) == SAMPLES for t in timings.values()), "incomplete run")
    after = int(next(s.split()[1] for s in lines if s.startswith("PSS ")))
    require(min(int(load), int(before), after) > 0, "bad load or memory reading")
    return dict(guest=name, abi=abi, mapped=[k for k, v in mapped.items() if v == "true"],
                load_ns=int(load), before_kib=int(before), after_kib=after, batch_ns=timings)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--openbridge", required=True, help="ADB serial")
    p.add_argument("--google", required=True, help="ADB serial")
    p.add_argument("--ld", required=True, type=Path, help="LDPlayer ld.exe")
    p.add_argument("--index", required=True, type=int, help="dedicated LDPlayer instance")
    p.add_argument("--output", type=Path, default=BUILD / "results.json")
    args = p.parse_args()
    devices = dict(openbridge=["adb", "-s", args.openbridge, "shell"],
                   google=["adb", "-s", args.google, "shell"],
                   houdini=[str(args.ld.resolve()), "-s", str(args.index)])
    hashes = {a: hashlib.sha256((BUILD / (a + ".apk")).read_bytes()).hexdigest()
              for a in ("arm", "x64")}
    guests = {k: verify(k, devices[k], hashes) for k in LIBS}
    pairs = [(k, a) for a in hashes for k in LIBS]
    rounds, seen = [], set()
    for r in range(12):
        # Balanced Latin square. Each combination occupies each position twice.
        order = [pairs[(r + i) % 6] for i in (0, 1, 5, 2, 4, 3)]
        offset = r % len(CASES)
        runs = [run(devices[k], k, a, offset, seen) for k, a in order]
        rounds.append(dict(offset=offset, runs=runs))
        print(f"Round {r + 1}/12 passed", flush=True)
    data = dict(guests=guests, apk_sha256=hashes, warmups=6, samples=SAMPLES,
                calls={k: v[0] for k, v in CASES.items()}, rounds=rounds)
    args.output.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
