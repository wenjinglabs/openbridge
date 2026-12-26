"""Validate Phase 2 crossover trials and generate the public tables and chart."""
import argparse
import json
from pathlib import Path
import re
from statistics import median

from measure import require
from phase1_report import APK, ART, NAMES, NEW, OLD, chart, dist, distributions, ratios, read, show
from transfer import CALLS, KINDS, SIZES

TRANSFER_NAMES = dict(chars="混合文本，读首尾", ascii="纯英文，读首尾", scan="全文滚动哈希",
                      utf="修改版 UTF-8 长度与编码", text="UTF-16 区间复制", region="字节区间读写",
                      read="借用字节数组，只读", write="借用字节数组，写回", repeat="同次调用借用两次")
TRANSFER_SWITCHES = {"variant0": "关闭文本直写", "variant1": "关闭缓冲复用优化",
                     "variant2": "关闭 ART 字符借用", "variant3": "关闭借用窗口"}


def check_durations(doc):
    for row in doc["rounds"]:
        for trial in row["runs"].values():
            values = [trial[k] for k in ("load_ns", "before_kib", "after_kib")]
            values += [t for ts in trial["batch_ns"].values() for t in ts]
            require(all(type(t) is int and t > 0 for t in values), "invalid sample")


def validate_art(doc, labels, apks):
    hashes = doc["sha256"]
    require(doc["api"] == apks["guests"][NEW]["api"] and doc["cpus"] == apks["guests"][NEW]["cpus"]
            and doc["pinned_cpu"] == 1, "different API/CPU")
    require(all(re.fullmatch("[0-9a-f]{64}", x) for x in hashes.values()), "malformed digest")
    for k in (OLD, NEW):
        require(hashes[k+"/libopenbridge.so"] == apks["guests"][k]["sha256"], k+" changed")
    plugins = [hashes[k+"/libopenbridge.so"] for k in labels if k != "native"]
    require(len(set(plugins)) == len(plugins), "duplicate bridge build")
    require(len(doc["rounds"]) % (2 * len(labels)) == 0, "incomplete rotation")
    for i, row in enumerate(doc["rounds"]):
        start = i % len(labels)
        expected = labels[start:] + labels[:start]
        if i // len(labels) % 2:
            expected = expected[::-1]
        require(tuple(row["runs"]) == expected, "unbalanced execution order")


def transfers(folder, apks, switches=False, *, repeat=False):
    name = "repeat" if repeat else "transfer-switches" if switches else "transfer"
    data = json.loads((folder/(name+".json")).read_text(encoding="utf-8"))
    labels = ("native", OLD, NEW) + (tuple(TRANSFER_SWITCHES) if switches else ())
    validate_art(data, labels, apks)
    require(data["format"] == 1 and data["environment"] == "standalone-art"
            and not data["profile"] and not data["check_jni"] and data["warmups"] == 4
            and data["calls"] == CALLS and data["samples"] >= 5 and len(data["rounds"]) >= 12, name)
    for i, row in enumerate(data["rounds"]):
        require(row["offset"] == i % len(SIZES), "invalid size sequence")
        for label, trial in row["runs"].items():
            require(trial["boundaries"] and not trial["rejected"]
                    and trial["isa"] == (86 if label == "native" else 64), "invalid process")
            require(set(trial["batch_ns"]) == set(CALLS), "missing transfer case")
            for times in trial["batch_ns"].values():
                require(len(times) == data["samples"] and all(type(t) is int and t > 0 for t in times),
                        "invalid transfer timings")
    return data


def timings(doc, key, label):
    return [median(row["runs"][label]["batch_ns"][key])/CALLS[key] for row in doc["rounds"]]


def wins(a, b):
    return sum(new < old for old, new in zip(a, b))


def transfer_tables(plain, switches, repeat):
    lines = ["# JNI 传输明细", "", "[结果概览](summary.md) · [测试代码](../android/transfer.c) · "
             "[Java 校验](../android/Transfer.java) · [原始批次](transfer.json) · [开关对照](transfer-switches.json)", "",
             f"共 {len(CALLS)} 种组合。每组 {len(plain['rounds'])} 轮，预热 4 批，测量 {plain['samples']} 批。"
             "耗时单位为 ns/次，括号是进程间 P25–P75。先取进程内中位数，再取各进程中位数。"
             "耗时降低为负表示回退。快于 P1 的轮数按同轮比较。保留全部批次。", "",
             "数组按字节计，文本按 UTF-16 码元计。修改版 UTF-8 的长度列为输入码元数。"
             "全文哈希遍历全部内容。读首尾只取两个码元及长度，不能作为全文吞吐量。"
             "零长度也执行 JNI 调用。跨页附近的长度不保证实际地址恰好位于页边界。", ""]
    for kind, name in TRANSFER_NAMES.items():
        lines.extend(["## "+name, "",
                      "| 长度 | 每批调用 | P1 | P2 | 同机原生 | 耗时降低 | 快于 P1 的轮数 |",
                      "| ---: | ---: | ---: | ---: | ---: | ---: | ---: |"])
        for n in SIZES:
            key = f"{kind}-{n}"
            if key not in CALLS:
                continue
            before, after, native = (timings(plain, key, k) for k in ART)
            change = 100*(1-median(after)/median(before))
            lines.append(f"| {n} | {CALLS[key]} | {show(before)} | {show(after)} | {show(native)} | "
                         f"{change:.1f}% | {wins(before, after)}/{len(after)} |")
        lines.append("")
    lines.extend(["## 复测与耗时上升的项目", "",
                  f"[复测全部原始批次](repeat.json)。保持原插件和负载，额外执行 {len(repeat['rounds'])} 轮。"
                  "每个长度起点都完整覆盖三种进程起点和正反两个方向。下表列出主对照或复测中 P2 中位耗时高于 P1 的所有项目，"
                  "未用复测替换前表。逐轮变化先按同一轮计算耗时降幅，再取中位数，因此与两组中位数的比值有差别。", "",
                  "| 路径 | 长度 | 主对照耗时降低 | 复测 P1 | 复测 P2 | 复测耗时降低 | 逐轮降幅中位数 | 快于 P1 |",
                  "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"])
    for key in CALLS:
        first = 100*(1-median(timings(plain, key, NEW))/median(timings(plain, key, OLD)))
        a, b = (timings(repeat, key, k) for k in (OLD, NEW))
        if first >= 0 and median(b) <= median(a):
            continue
        kind, n = key.split("-")
        paired = median(100*(1-y/x) for x, y in zip(a, b))
        lines.append(f"| {TRANSFER_NAMES[kind]} | {n} | {first:.1f}% | {show(a)} | {show(b)} | "
                     f"{100*(1-median(b)/median(a)):.1f}% | {paired:.1f}% | {wins(a,b)}/{len(b)} |")
    lines.extend(["", "## 逐项关闭优化", "",
                  f"{len(switches['rounds'])} 轮，每项 {switches['samples']} 批。每列只关闭一个选项，"
                  "表内为同组中位耗时，不能把各列差值相加。其余组合可在原始批次中查找。", "",
                  "| 路径 | 长度 | P2 | "+" | ".join(TRANSFER_SWITCHES.values())+" |",
                  "| --- | ---: | ---: |"+" ---: |"*len(TRANSFER_SWITCHES)])
    for kind in KINDS:
        for n in (16, 4096, 16384, 65536):
            key = f"{kind}-{n}"
            if key not in CALLS:
                continue
            cells = [f"{median(timings(switches, key, k)):,.2f}" for k in (NEW, *TRANSFER_SWITCHES)]
            lines.append(f"| {TRANSFER_NAMES[kind]} | {n} | "+" | ".join(cells)+" |")
    return "\n".join(lines)+"\n"


def report(folder):
    apks = [read(folder, k, APK) for k in ("apk-a", "apk-b")]
    a, b = apks
    require(set(a["guests"]) == {OLD, NEW} and set(a["apk_sha256"]) == {"arm", "x64"}
            and len(set(a["apk_sha256"].values())) == 2, "missing or duplicate APK")
    require(a["guests"] == b["guests"] and a["apk_sha256"] == b["apk_sha256"], "crossover inputs")
    require(len(a["rounds"]) == len(b["rounds"]) and len(a["rounds"]) % 20 == 0, "unbalanced crossover")
    for key in (OLD, NEW):
        guest = a["guests"][key]
        require(guest["abi"] == "x86_64" and guest["library"] == "libopenbridge.so", "wrong guest")
        for field in ("api", "build", "cpus"):
            require(guest[field] == a["guests"][NEW][field], "different Android images")
    order = (OLD, OLD+"_native", NEW, NEW+"_native")
    for doc in apks:
        check_durations(doc)
        for i, row in enumerate(doc["rounds"]):
            require(list(row["runs"]) == [order[(i+j)%4] for j in (0, 1, 3, 2)], "APK rotation")
    labels = ("native", OLD, NEW)
    isolated = read(folder, "isolated", labels)
    toggles = read(folder, "switches", (*labels, "variant0", "variant1"))
    for d in (isolated, toggles):
        check_durations(d)
        validate_art(d, labels if d is isolated else (*labels, "variant0", "variant1"), a)
        for key, digest in a["apk_sha256"].items():
            require(d["sha256"][key+".apk"] == digest, "APK changed")
        for key in ("standalone.dex", "arm64-v8a/libobwork.so", "x86_64/libobwork.so"):
            require(d["sha256"][key] == isolated["sha256"][key], "standalone changed")
    sizes = transfers(folder, a)
    off = transfers(folder, a, switches=True)
    repeat = transfers(folder, a, repeat=True)
    require(repeat["sha256"] == sizes["sha256"] and repeat["samples"] == sizes["samples"]
            and len(repeat["rounds"]) % (2 * len(ART) * len(SIZES)) == 0, "unbalanced transfer repeat")
    for key in ("standalone.dex", "arm64-v8a/libobtransfer.so", "x86_64/libobtransfer.so"):
        require(sizes["sha256"][key] == off["sha256"][key], "transfer driver changed")
    variants = [doc["sha256"][key] for doc in (toggles, off)
                for key in doc["sha256"] if key.startswith("variant")]
    require(len(variants) == len(set(variants)) == 6, "missing or repeated switch build")
    trials = a["rounds"] + b["rounds"]
    results = list(ratios(trials))
    lines = ["# OpenBridge 2.0 第二阶段实测", "",
             "[方法和结论](../PHASE2.md) · [正确性记录](validation.md) · [传输明细](transfers.md) · "
             "[报告生成器](../phase2_report.py)", "",
             "![P1 和 P2 的原生吞吐量占比](throughput.svg)", "",
             "## 安装 APK 后的交叉测试", "",
             f"两台实例交换插件，共 {len(trials)} 轮、{len(trials)*4} 个独立应用进程。"
             "每个进程预热 6 批，测量 11 批。先取进程内中位数，再取跨进程中位数。"
             "除另注外，单位为 ns/次，数值越低越好。括号为进程间 P25–P75。"
             "吞吐占比等于同机原生耗时除以转译耗时。负的降低比例表示回退。", "",
             "| 工作负载 | P1 | P2 | P2 同机原生 | 耗时降低 | P2 额外耗时 | P2 原生吞吐占比 |",
             "| --- | ---: | ---: | ---: | ---: | ---: | ---: |"]
    for m in results:
        lines.append("| {name} | {old:.2f} | {new:.2f} | {native:.2f} | {reduction:.1f}% | "
                     "{delta:+.2f} | {new_rate:.1f}% |".format(**m))
    lines.extend(["", "### 交换前后", "",
                  "两次独立测试均使用 P1、P2 和各自同机的原生对照。每列列出 P2 相对 P1 的耗时降低比例，"
                  "括号内为同轮比较时 P2 更快的轮数。两个方向相互矛盾时，不认定为稳定提速。", "",
                  "| 工作负载 | [第一次](apk-a.json) | [交换后](apk-b.json) | 合计 |",
                  "| --- | ---: | ---: | ---: |"])
    for key, label in NAMES.items():
        fields = []
        for rows in (a["rounds"], b["rounds"], trials):
            before, after = (dist(rows, tag, key) for tag in (OLD, NEW))
            fields.append(f"{100*(1-median(after)/median(before)):.1f}% ({wins(before, after)}/{len(rows)})")
        lines.append(f"| {label} | "+" | ".join(fields)+" |")
    lines.extend(["", "### 耗时与内存分布", ""])
    lines += distributions(trials, {OLD:"P1", NEW:"P2", OLD+"_native":"P1 同机原生", NEW+"_native":"P2 同机原生"})
    for name, doc in (("交换前", a), ("交换后", b)):
        lines += ["", "### "+name+"的耗时与内存分布", ""]
        lines += distributions(doc["rounds"], {OLD:"P1", NEW:"P2", OLD+"_native":"P1 同机原生",
                                                 NEW+"_native":"P2 同机原生"})
    lines += ["", "## 独立 ART 进程", "",
              f"[{len(isolated['rounds'])} 轮原始数据](isolated.json)。额外入口直接调用原 APK 的批处理逻辑。"
              "进程、加载方式及 PSS 来源与应用测试有别，独立统计。", ""]
    lines += distributions(isolated["rounds"], {OLD:"P1", NEW:"P2", "native":"同机原生"})
    lines += ["", "### 开关对照", "",
              f"[{len(toggles['rounds'])} 轮原始数据](switches.json)。保留 P1 的整数入口和参数计划。"
              "全部关闭表示仅关闭 P2 的五个新选项，仍保留公共结构改动。", ""]
    lines += distributions(toggles["rounds"], {NEW:"P2", "variant0":"关闭按需浮点环境",
                                                "variant1":"全部关闭", OLD:"P1"})
    lines += ["", "## 不同长度的 JNI 传输", "",
              f"[共 {len(CALLS)} 种组合、复测与开关对照](transfers.md)。以下各行在独立 ART 中分别测量。"
              "小于原生耗时只适用于该操作及数据布局。", "",
              "| 路径 | 长度 | P1 | P2 | 原生 | P1 耗时 ÷ P2 耗时 | 快于 P1 |",
              "| --- | ---: | ---: | ---: | ---: | ---: | ---: |"]
    for kind, n in (("utf",16), ("utf",4096), ("text",4096), ("chars",65536), ("ascii",65536),
                    ("scan",4096), ("scan",65536), ("region",4096), ("read",65536),
                    ("write",65536), ("repeat",65536)):
        old, new, control = [timings(sizes, f"{kind}-{n}", k) for k in ART]
        lines.append(f"| {TRANSFER_NAMES[kind]} | {n} | {median(old):,.2f} | {median(new):,.2f} | "
                     f"{median(control):,.2f} | {median(old)/median(new):.2f}× | {wins(old,new)}/{len(old)} |")
    lines += ["", "## 主要输入的 SHA-256", ""]
    for label, digest in {**a["apk_sha256"], **{k:v["sha256"] for k,v in a["guests"].items()}}.items():
        lines.append(f"- `{label}`  `{digest}`")
    return {"summary.md": "\n".join(lines)+"\n", "transfers.md": transfer_tables(sizes, off, repeat),
            "throughput.svg": chart(results, len(trials), phase=2)}


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("folder", nargs="?", type=Path, default=Path(__file__).with_name("phase2"))
    ap.add_argument("--check", action="store_true", help="fail if tracked results differ")
    args = ap.parse_args()
    # A new checkout can have a different signing key and ELF Build ID.
    # Only the archived series promises identical inputs across phases.
    if args.folder.resolve() == Path(__file__).resolve().with_name("phase2"):
        prior = read(args.folder.parent/"phase1", "apk-a", APK)
        now = read(args.folder, "apk-a", APK)
        require(prior["guests"][NEW] == now["guests"][OLD]
                and prior["apk_sha256"] == now["apk_sha256"], "archived Phase 1 inputs changed")
    for name, content in report(args.folder).items():
        path = args.folder/name
        if args.check:
            require(path.read_text(encoding="utf-8") == content, "stale "+name)
        else:
            path.write_text(content, encoding="utf-8", newline="\n")
    print("Phase 2 batches, crossover, rotations, input hashes and summaries verified")
