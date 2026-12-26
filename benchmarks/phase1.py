"""Interleave native and multiple OpenBridge builds in isolated ART processes."""
import argparse
import hashlib
import json
from pathlib import Path
import statistics as stats
import subprocess
import tempfile
from uuid import uuid4
import zipfile

from measure import BUILD, CASES, SAMPLES, require


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def parse(text, arm, count):
    data = {name: [] for name in CASES}
    lines = text.strip().splitlines()
    require(lines and lines[-1] == "DONE", "no completion marker: " + text[-600:])
    load, isa, before = [int(x) for x in next(l for l in lines if l.startswith("LOAD ")).split()[1:]]
    require(isa == (64 if arm else 86), "ISA mismatch")
    after = int(next(l for l in lines if l.startswith("PSS ")).split()[1])
    require(min(load, before, after) > 0, "invalid process measurement")
    for line in lines:
        if not line.startswith("B "):
            continue
        _, name, index, n, ns, result = line.split()
        require(CASES[name] == (int(n), int(result)), "incorrect " + name)
        require(int(index) == len(data[name]) and int(ns) > 0, "bad timing batch")
        data[name].append(int(ns))
    require(all(len(values) == count for values in data.values()), "incomplete trial")
    return dict(isa=isa, batch_ns=data, load_ns=load, before_kib=before, after_kib=after)


def run_art(args, files, calls, warmups, offsets, entry, parse_run, suffix=""):
    def adb(*cmd):
        result = subprocess.run(["adb", "-s", args.serial, *cmd], capture_output=True, timeout=120)
        if result.returncode:
            raise RuntimeError((result.stdout+result.stderr).decode(errors="replace")[-1700:])
        if args.profile:
            return (result.stdout+result.stderr).decode(errors="replace").replace("\r", "").strip()
        return result.stdout.decode(errors="replace").replace("\r", "").strip()

    def sh(cmd):
        return adb("shell", cmd)

    require(sh("getprop ro.dalvik.vm.native.bridge") in ("0", ""), "use a stock reference AVD")
    require(sh("getprop ro.product.cpu.abi") == "x86_64", "use an x86_64 device")
    labels = ["native", "previous", "candidate"]
    files["previous/libopenbridge.so"] = args.previous
    files["candidate/libopenbridge.so"] = args.candidate
    for i, extra in enumerate(args.extra):
        labels.append(f"variant{i}")
        files[labels[-1]+"/libopenbridge.so"] = extra

    hashes = {name:sha(path) for name, path in files.items()}
    workspace = "/data/local/tmp/ob-art-" + uuid4().hex
    cwd = f"cd {workspace} && "
    report = dict(format=1, environment="standalone-art", api=int(sh("getprop ro.build.version.sdk")),
                  cpus=int(sh("nproc")), check_jni=args.check_jni, pinned_cpu=1, profile=args.profile,
                  sha256=hashes, calls=calls,
                  warmups=warmups, samples=args.samples, rounds=[])
    sh("umask 077 && mkdir "+workspace)
    try:
        sh(cwd+"mkdir arm64-v8a x86_64 "+" ".join(labels)+" && "
           "cp /apex/com.android.art/bin/dalvikvm64 . && chmod 500 dalvikvm64")
        for name, path in files.items():
            adb("push", str(path), workspace+"/"+name)
            require(sh(cwd+"sha256sum "+name).split()[0] == hashes[name], "file mismatch")
        for r in range(args.rounds):
            offset = r % offsets
            order = labels[r % len(labels):]+labels[:r % len(labels)]
            if r // len(labels) % 2:
                order.reverse()
            runs = {}
            for label in order:
                arm = label != "native"
                apk, abi = ("arm", "arm64-v8a") if arm else ("x64", "x86_64")
                flags = "-Xcheck:jni " if args.check_jni else ""
                if arm:
                    flags += "-Xforce-nb-testing -XX:NativeBridge=libopenbridge.so "
                classpath = f":{workspace}/{apk}.apk" if apk+".apk" in files else ""
                text = sh(cwd+f"export LD_LIBRARY_PATH={workspace}/{label} && "
                          f"exec taskset 2 ./dalvikvm64 {flags}-Djava.library.path={workspace}/{abi} "
                          f"-cp {workspace}/standalone.dex{classpath} {entry} {offset} {args.samples} {apk}{suffix}")
                lines = text.splitlines()
                runs[label] = parse_run("\n".join(l for l in lines if not l.startswith("OB_PROFILE ")), arm, args.samples)
                if args.profile:
                    stages = {}
                    for line in lines:
                        if line.startswith("OB_PROFILE "):
                            _, slot, count, *times = line.split()
                            stages[slot] = [int(count), *map(int, times)]
                    runs[label]["stage_totals_ns"] = stages
            report["rounds"].append(dict(offset=offset, runs=runs))
            print(f"Round {r+1}/{args.rounds}", flush=True)
    finally:
        # The device-side path is a private, newly created random directory.
        sh(f"rm -rf {workspace}")
    args.output.parent.mkdir(exist_ok=True, parents=True)
    return report


def measure(args):
    files = {"standalone.dex": BUILD/"standalone/classes.dex",
             "arm.apk": BUILD/"arm.apk", "x64.apk": BUILD/"x64.apk"}
    with tempfile.TemporaryDirectory() as tmp:
        for apk, abi in (("arm", "arm64-v8a"), ("x64", "x86_64")):
            lib = Path(tmp)/apk
            with zipfile.ZipFile(files[apk+".apk"]) as archive:
                lib.write_bytes(archive.read("lib/"+abi+"/libobwork.so"))
                dex = archive.read("classes.dex")
            if apk == "arm":
                driver = dex
            else:
                require(driver == dex, "Java driver differs across ABIs")
            files[abi+"/libobwork.so"] = lib
        report = run_art(args, files, {k:v[0] for k,v in CASES.items()}, 6, len(CASES), "ob.Standalone", parse)
    args.output.write_text(json.dumps(report, indent=2)+"\n", encoding="utf-8")
    for label in report["rounds"][0]["runs"]:
        print(label, {k:round(stats.median(stats.median(row["runs"][label]["batch_ns"][k])/n
                                           for row in report["rounds"]), 2) for k,n in report["calls"].items()})


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--serial", required=True)
    ap.add_argument("--previous", required=True, type=Path)
    ap.add_argument("--candidate", default=BUILD.parent/"build-art/libopenbridge.so", type=Path)
    ap.add_argument("--extra", action="append", default=[], type=Path)
    ap.add_argument("--output", default=BUILD/"phase1.json", type=Path)
    ap.add_argument("--rounds", type=int, default=12)
    ap.add_argument("--samples", type=int, default=SAMPLES)
    ap.add_argument("--check-jni", action="store_true")
    ap.add_argument("--profile", action="store_true", help="record diagnostic stage samples")
    options = ap.parse_args()
    require(1 <= options.rounds <= 100 and 1 <= options.samples <= 100, "invalid trial counts")
    measure(options)
