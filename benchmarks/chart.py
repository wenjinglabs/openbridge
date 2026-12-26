"""Regenerate the README chart and the full tables using only Python's stdlib."""
import json
import sys
from pathlib import Path
from statistics import median, quantiles

HERE = Path(__file__).resolve().parent
SERIES = {
    "openbridge": ("OpenBridge 1.0", "AOSP", "#007464"),
    "houdini": ("LDPlayer 14", "libhoudini", "#AE4B10"),
    "google": ("Google APIs", "libndk_translation", "#3D56B6"),
}
ROWS = {
    "add": ("Integer add", "ns/call", 0),
    "mix": ("Xorshift × 256", "ns/call", 0),
    "chars": ("String access", "ns/call", 0),
    "bytes": ("4 KiB bytes", "ns/call", 0),
    "floats": ("4 KiB floats", "ns/call", 0),
    "load_ns": ("Load + first JNI", "ms", 2),
    "after_kib": ("Process PSS", "MiB", 2),
}


def summarize(data, abi):
    stats = {}
    for r in data["rounds"]:
        runs = [v for v in r["runs"] if v["abi"] == abi]
        if len(runs) != len(SERIES) or {v["guest"] for v in runs} != SERIES.keys():
            raise ValueError("missing or duplicate guest")
        for v in runs:
            for k in ROWS:
                if k in data["calls"]:
                    times = v["batch_ns"][k]
                    if len(times) != data["samples"] or min(times) <= 0:
                        raise ValueError("invalid batch")
                    x = median(times) / data["calls"][k]
                else:
                    x = v[k] / (1e6 if k == "load_ns" else 1024)
                stats.setdefault((k, v["guest"]), []).append(x)
    return stats


def table(stats):
    yield "| Metric | " + " | ".join(label for label, _, _ in SERIES.values()) + " |"
    yield "| --- | ---: | ---: | ---: |"
    for k, (name, unit, _) in ROWS.items():
        cells = []
        for guest in SERIES:
            a, b, c = quantiles(stats[k, guest], n=4, method="inclusive")
            cells.append(f"{b:.2f} ({a:.2f}–{c:.2f})")
        yield f"| {name} ({unit}) | " + " | ".join(cells) + " |"


def chart(data, stats):
    svg = ['<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1080 824" width="1080" height="824" role="img">',
           '<title>ARM64 JNI benchmark on three Android configurations</title>',
           '<desc>Lower is better. Bars start at zero and use a separate scale per row. '
           'The final rows cover load time and total test process memory.</desc>',
           '<rect width="1080" height="824" rx="20" fill="#F7F9FC"/>']
    ink, gray = "#14273C", "#4C6076"

    def text(x, y, value, size=18, color=ink, weight=400):
        svg.append(f'<text x="{x}" y="{y}" fill="{color}" font-size="{size}" '
                   f'font-family="Arial, Helvetica, sans-serif" font-weight="{weight}">{value}</text>')

    def rect(x, y, w, h, color, radius=0):
        svg.append(f'<rect x="{x}" y="{y}" width="{w:.2f}" height="{h}" rx="{radius}" fill="{color}"/>')

    text(32, 49, "ARM64 on x86-64", 34, ink, 700)
    text(32, 82, f'JNI microbenchmarks   /   {len(data["rounds"])} rounds   /   Median   /   Lower is better', 21, gray)
    rect(30, 104, 1020, 1, "#CED8E3")
    text(32, 147, "Workload", 22, ink, 700)
    text(32, 175, "Per-call latency", 18, gray)
    cols = [308, 563, 818]
    for x, (key, (name, engine, color)) in zip(cols, SERIES.items()):
        text(x, 147, name, 24, color, 700)
        android = {36: "16", 34: "14"}[data["guests"][key]["api"]]
        text(x, 175, engine + " · Android " + android, 16, gray)

    for i, (k, (name, unit, decimals)) in enumerate(ROWS.items()):
        y = 197 + i * 76
        if i == 5:
            rect(15, y, 1050, 161, "#E9EFF6", 12)
        elif i < 5 and i % 2 == 0:
            rect(15, y, 1050, 74, "#FFFFFF", 10)
        y += 8 if i >= 5 else 0
        text(32, y + 34, name, 23, ink, 700)
        text(32, y + 58, unit, 18, gray)
        values = [median(stats[k, g]) for g in SERIES]
        for x, v, (_, _, color) in zip(cols, values, SERIES.values()):
            text(x, y + 36, f"{v:,.{decimals}f}", 27, ink, 700)
            rect(x, y + 48, 215, 10, "#D8E1EB", 3)
            rect(x, y + 48, 215 * v / max(values), 10, color, 2)
    text(32, 776, "Compare bars within each row. Each scale runs from zero to that row’s highest value.", 19, gray)
    text(32, 805, "Different Android images. PSS covers the entire test process. No game or FPS measurements.", 18, gray)
    return "\n".join([*svg, "</svg>", ""])


def main(path):
    data = json.loads(path.read_text(encoding="utf-8"))
    arm = summarize(data, "arm")
    native = summarize(data, "x64")
    lines = ["# JNI measurements", "", "Median (P25–P75) across processes, using inclusive quartiles. "
             "See [method](README.md) and [raw batches](results.json).", "",
             "## ARM64", "", *table(arm), "", "## Native x86-64 control", "", *table(native), ""]
    path.with_name("summary.md").write_text("\n".join(lines), encoding="utf-8", newline="\n")
    path.with_name("comparison.svg").write_text(chart(data, arm), encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main(Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "results.json")
