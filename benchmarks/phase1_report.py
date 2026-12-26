"""Check raw Phase 1 trials, then build summary.md and throughput.svg from scratch."""
import argparse
import json
from pathlib import Path
from statistics import median, quantiles

from measure import CASES, SAMPLES, require

NAMES = dict(add="整数加法", mix="整数循环 × 256", chars="UTF-16 字符串",
             bytes="4 KiB 字节数组", floats="4 KiB 浮点数组")
OLD, NEW = "previous", "candidate"
APK = (OLD, NEW, OLD+"_native", NEW+"_native")
ART = (OLD, NEW, "native")


def read(folder, name, labels):
    doc = json.loads((folder/(name+".json")).read_text(encoding="utf-8"))
    require(doc["format"] == 1 and doc["samples"] == SAMPLES and doc["warmups"] == 6, name)
    require(doc["calls"] == {k:v[0] for k,v in CASES.items()}, name+" calls")
    installed = name.startswith("apk-")
    require(doc["environment"] == ("installed-apk" if installed else "standalone-art"), name)
    if not installed:
        require(not doc["check_jni"] and doc["profile"] == (name == "diagnostic"), name+" mode")
    rows = doc["rounds"]
    require(len(rows) >= (10 if name == "diagnostic" else 12), name+" trials")
    for i, row in enumerate(rows):
        require(row["offset"] == i % len(CASES) and set(row["runs"]) == set(labels), name+" order")
        for key, trial in row["runs"].items():
            arm = not key.endswith("native")
            if installed:
                require(trial["abi"] == ("arm" if arm else "x64"), name+" ABI")
                require(trial["mapped"] == (["openbridge"] if arm else []), name+" plugin")
            else:
                require(trial["isa"] == (64 if arm else 86), name+" ISA")
            require(min(trial[k] for k in ("load_ns","before_kib","after_kib")) > 0, name+" process")
            require(set(trial["batch_ns"]) == set(CASES), name+" missing workload")
            for values in trial["batch_ns"].values():
                require(len(values) == SAMPLES and min(values) > 0, name+" batch")
    return doc


def dist(rows, label, case):
    vals = []
    for row in rows:
        trial = row["runs"][label]
        if case in CASES:
            vals.append(median(trial["batch_ns"][case])/CASES[case][0])
        elif case == "load":
            vals.append(trial["load_ns"]/1000)
        else:
            vals.append(trial["after_kib"])
    return vals


def show(vals):
    q1, center, q3 = quantiles(vals, n=4, method="inclusive")
    return f"{center:,.2f} ({q1:,.2f}–{q3:,.2f})"


def distributions(rows, columns):
    lines = ["| 工作负载 | " + " | ".join(columns.values())+" |",
             "| --- |"+" ---: |"*len(columns)]
    for key, name in {**NAMES, "load":"加载与首次调用，µs", "pss":"结束时进程 PSS，KiB"}.items():
        fields = [show(dist(rows, label, key)) for label in columns]
        lines.append("| " + " | ".join([name]+fields)+" |")
    return lines


def ratios(rows):
    for key, name in NAMES.items():
        old, new, old_control, native = (median(dist(rows, label, key)) for label in APK)
        yield dict(name=name, old=old, new=new, native=native, old_control=old_control,
                   old_rate=100*old_control/old, new_rate=100*native/new, reduction=100*(1-new/old),
                   delta=new-native, multiple=new/native)


def stages(rows):
    names = list(CASES)
    data = {key: [] for key in names}
    for r in rows:
        # The benchmark loads arch first (slot 0). Other stubs are allocated
        # on first use, starting at the offset of the first warmup batch.
        sums = r["runs"][NEW]["stage_totals_ns"]
        require(set(sums) == set("12345"), "incomplete profile")
        for slot, values in sums.items():
            key = names[(int(slot)-1+r["offset"]-6)%len(names)]
            count, *totals = values
            expected = (CASES[key][0]*(SAMPLES+6)-256)//32
            require(count == 1 << (expected.bit_length()-1) and len(totals) == 9, "profile count")
            services = dict(add=0, mix=0, chars=3, bytes=2, floats=2)[key]
            require(totals[-1] == services*count, "profile service count")
            data[key].append([x/count for x in totals])
    lines = ["| 工作负载 | 时钟 | 分派 | 参数 | 调用帧 | 执行 | 提交 | 退出 | 其中 JNI 服务 | 服务次数 |",
             "| --- |"+" ---: |"*9]
    for key, samples in data.items():
        lines.append("| "+NAMES[key]+" | "+" | ".join(f"{median(s):.1f}" for s in zip(*samples))+" |")
    return lines


def report(folder):
    a, b = [read(folder, k, APK) for k in ("apk-a", "apk-b")]
    plain = read(folder, "isolated", ART)
    toggles = read(folder, "switches", (*ART, "variant0", "variant1"))
    diag = read(folder, "diagnostic", ART)
    for k in ("guests", "apk_sha256"):
        require(a[k] == b[k], "different APK crossover inputs")
    require(len(a["rounds"]) == len(b["rounds"]), "unbalanced crossover")
    for d in (plain, toggles, diag):
        require(d["sha256"]["standalone.dex"] == plain["sha256"]["standalone.dex"], "driver changed")
        require(d["api"] == a["guests"][NEW]["api"] and d["cpus"] == a["guests"][NEW]["cpus"],
                "different API or CPU count")
        for key in ("arm", "x64"):
            require(d["sha256"][key+".apk"] == a["apk_sha256"][key], "APK changed")
        for key in ([OLD] if d is diag else [OLD, NEW]):
            require(d["sha256"][key+"/libopenbridge.so"] == a["guests"][key]["sha256"], "DSO changed")
    variants = [toggles["sha256"][key+"/libopenbridge.so"] for key in (OLD, NEW, "variant0", "variant1")]
    require(len(set(variants)) == len(variants), "duplicate build in switch comparison")
    trials = a["rounds"] + b["rounds"]
    lines = ["# OpenBridge 2.0 第一阶段实测", "",
             "[方法和局限](../PHASE1.md) · [生成脚本](../phase1_report.py) · [架构](../../docs/OPENBRIDGE-2.md)", "",
             "![旧版和候选版的五项原生吞吐占比](throughput.svg)", "",
             "## 安装 APK 后的交叉测试", "",
             f"合计 {len(trials)} 轮，{4*len(trials)} 个独立应用进程。除另注外，耗时单位为 ns/次，越低越好。"
             "每个进程先预热 6 批，每项测量 11 批。先取进程内中位数，再取跨进程中位数。"
             "括号为进程间 P25–P75，采用包含端点的四分位数。保留全部批次。", "",
             "| 工作负载 | 旧版 | 候选版 | 候选版同机原生 | 耗时降低 | 每次额外 ns | 耗时倍数 | 原生吞吐占比 |",
             "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"]
    results = list(ratios(trials))
    for m in results:
        lines.append(("| {name} | {old:.2f} | {new:.2f} | {native:.2f} | {reduction:.1f}% | "
                      "{delta:+.2f} | {multiple:.2f}× | {new_rate:.1f}% |").format(**m))
    lines += ["", "旧版和候选版各自使用同一实例、同一轮里的 x86-64 APK 作为原生对照。"
              "图表显示两组中位耗时之比。每行独立比较，不能用来推算整机性能。", ""]
    lines += ["### 同轮对比", "", "逐轮计算耗时降低比例，再取中位数。数值为负时表示该轮更慢。"
              "上表先分别求中位耗时再计算比例，因此两种统计结果可能有差异。", "",
              "| 工作负载 | 交换前更快轮数 | 交换后更快轮数 | 逐轮耗时降低，% (P25–P75) |",
              "| --- | ---: | ---: | ---: |"]
    for key, name in NAMES.items():
        def savings(rows):
            return [100*(1-n/o) for n,o in zip(dist(rows, NEW, key), dist(rows, OLD, key))]
        wins = [f"{sum(t > 0 for t in savings(doc['rounds']))}/{len(doc['rounds'])}" for doc in (a, b)]
        lines.append(f"| {name} | {wins[0]} | {wins[1]} | {show(savings(trials))} |")
    lines.append("")
    columns = {OLD:"优化版 1.x", OLD+"_native":"旧版同机原生", NEW:"2.0 候选版", NEW+"_native":"候选版同机原生"}
    for title, rows in (("合并分布", trials), ("交换前 [原始数据](apk-a.json)", a["rounds"]),
                        ("交换后 [原始数据](apk-b.json)", b["rounds"])):
        lines += ["### "+title, ""] + distributions(rows, columns) + [""]
    lines += ["## 独立 ART 进程", "", f"[{len(plain['rounds'])} 轮原始数据](isolated.json)。"
              "使用原始 APK 中的同一批测量代码。额外入口、进程模型、PSS 读取方式与应用测试不同，单独报告。", ""]
    lines += distributions(plain["rounds"], {OLD:"优化版 1.x", NEW:"2.0 候选版", "native":"同机原生"})
    lines += ["", "### 构建开关对照", "", f"[{len(toggles['rounds'])} 轮原始数据](switches.json)。"
              "各变体每次只关闭一个选项，仍保留公共代码改动。各项收益会重叠，不能相加。", ""]
    lines += distributions(toggles["rounds"], {NEW:"候选版", "variant0":"关闭寄存器入口", "variant1":"关闭参数计划",
                                               OLD:"优化版 1.x", "native":"同机原生"})
    lines += ["", "### 独立诊断构建", "", f"[{len(diag['rounds'])} 轮原始数据](diagnostic.json)。"
              "关闭寄存器入口，让全部方法通过通用执行器。每个线程、每个入口跳过前 256 次，每 32 次抽样一次，"
              "每轮取最后一个完整的 2 的幂次样本数，以样本均值的跨进程中位数显示。计时范围包含读取时钟和插桩的成本。"
              "时钟列为连续两次读取的间隔。JNI 服务已包含在执行列内。所列数值只用于判断相对开销，不能相加当作正式耗时。", ""]
    lines += stages(diag["rounds"])
    lines += ["", "## 输入校验", "", "所有原始数据均含 APK 或插件的 SHA-256。主测试文件如下。", ""]
    for label, digest in {**a["apk_sha256"], **{k:v["sha256"] for k,v in a["guests"].items()}}.items():
        lines.append(f"- `{label}`  `{digest}`")
    return "\n".join(lines)+"\n", chart(results, len(trials))


def chart(results, rounds, phase=1):
    from html import escape
    heading = {1: "第一阶段", 2: "第二阶段"}[phase]
    prior_label = {1: "优化版 1.x", 2: "2.0 第一阶段"}[phase]
    width, height = 1100, 622
    x, span, top = 240, 640, 172
    axis = max(100, max((int(m[k])//25+1)*25 for m in results for k in ("old_rate", "new_rate")))
    ink, muted, prior, current = "#122c44", "#465e74", "#879bb1", "#007a69"
    svg = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" width="{width}" height="{height}" role="img" aria-labelledby="title desc">',
           f'<title id="title">OpenBridge 2.0 {heading}与 x86-64 原生吞吐量对照</title>',
           '<desc id="desc">'+escape("。".join(f"{m['name']}从 {m['old_rate']:.1f}% 到 {m['new_rate']:.1f}%" for m in results))+'</desc>',
           '<rect width="100%" height="100%" rx="18" fill="#f8fafc"/>',
           '<g font-family="Inter,Segoe UI,Microsoft YaHei,Noto Sans CJK SC,sans-serif">']

    def label(at, y, message, size=17, color=ink, weight=400, anchor="start"):
        svg.append(f'<text x="{at}" y="{y}" text-anchor="{anchor}" fill="{color}" font-size="{size}" '
                   f'font-weight="{weight}">{escape(str(message))}</text>')

    def bar(at, y, size, fill):
        svg.append(f'<rect x="{at}" y="{y}" width="{size:.2f}" height="14" rx="4" fill="{fill}"/>')

    label(36, 40, f"OPENBRIDGE   /   2.0     ·     PHASE {phase}", 15, current, 700)
    label(36, 83, "ARM64 转译能达到多少原生吞吐量？", 29, ink, 700)
    label(36, 116, "同源 x86-64 = 100%     ·     越长越快", 17, muted)
    bar(644, 102, 28, prior)
    label(682, 115, prior_label, 17, muted, 600)
    bar(834, 102, 28, current)
    label(872, 115, f"2.0 {heading}", 17, current, 600)
    label(1060, 155, "新版额外耗时", 15, muted, 600, "end")
    for tick in range(0, axis+1, 25):
        left = x + tick*span/axis
        color = "#99aebe" if tick == 100 else "#d4dee8"
        svg.append(f'<path d="M {left} 163 V 548" stroke="{color}" stroke-dasharray="4 4"/>')
        label(left, 155, str(tick)+"%", 15, muted, 500, "middle")
    for i, m in enumerate(results):
        y = top + 79*i
        label(36, y+28, m["name"], 19, ink, 600)
        for j, (field, fill) in enumerate((("old_rate", prior), ("new_rate", current))):
            length = m[field]*span/axis
            bar(x, y+23*j, length, fill)
            label(x+length+10, y+13+23*j, f"{m[field]:.1f}%", 16, current if j else muted, 700 if j else 500)
        label(1060, y+27, f"{m['delta']:+.1f} ns", 18, ink, 600, "end")
    svg.append('<path d="M 36 562 H 1064" stroke="#d4dee8"/>')
    label(36, 597, f"Android 16   /   2 个实例交换插件   /   {rounds} 轮、{rounds*4} 个应用进程   /   各项独立统计，不能推算游戏帧率", 16, muted)
    return "\n".join(svg+["</g>", "</svg>", ""])


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("folder", nargs="?", type=Path, default=Path(__file__).with_name("phase1"))
    ap.add_argument("--check", action="store_true", help="fail if tracked results differ")
    args = ap.parse_args()
    summary, svg = report(args.folder)
    for filename, content in (("summary.md", summary), ("throughput.svg", svg)):
        path = args.folder/filename
        if args.check:
            require(path.read_text(encoding="utf-8") == content, "stale "+filename)
        else:
            path.write_text(content, encoding="utf-8", newline="\n")
    print("Phase 1 batches, input hashes and summaries verified")
