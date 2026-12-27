# OpenBridge 2.0 P3 开发版与雷电 Houdini

[返回项目首页](../../README.md) · [逐批计时 CSV](timings.csv) · [高清 PNG](openbridge-vs-ldplayer.png) · [五项短调用的 C 源码](../android/work.c)

2026 年 12 月 26 日（UTC），在同一台 Windows 11 电脑上对比两种 Android 环境。五项 JNI 短调用中，OpenBridge 每项都在 60 轮中用时更短。换成像素调色，两组的中位耗时只差约 2 ns。zlib 压缩和解压则各有 35 轮是雷电用时更短。

![OpenBridge 与雷电的八项 ARM64 负载对比，具体数据见下表](openbridge-vs-ldplayer.png)

## 每次调用的中位耗时

吞吐倍数等于雷电耗时除以 OpenBridge 耗时。以未舍入的数字计算。最后一列统计同一轮中 OpenBridge 耗时更短的次数。

| 任务 | CSV 标识 | OpenBridge P3（ns） | 雷电（ns） | 吞吐倍数 | OpenBridge 用时更短 |
|---|---|---:|---:|---:|---:|
| 整数加法 | add | 39.16 | 257.90 | 6.59× | 60/60 |
| 固定移位与异或 × 256 | mix | 40.92 | 638.78 | 15.61× | 60/60 |
| UTF-16 长度与首尾码元 | chars | 96.09 | 518.81 | 5.40× | 60/60 |
| 4 KiB 字节数组读写 | bytes | 215.76 | 598.08 | 2.77× | 60/60 |
| 4 KiB 浮点数组读写 | floats | 217.27 | 640.94 | 2.95× | 60/60 |
| 256 像素调色 | pixels | 1,315.91 | 1,313.87 | 1.00× | 14/36 |
| 4 KiB zlib 压缩 | deflate | 484,694.33 | 82,087.67 | 0.17× | 1/36 |
| 4 KiB zlib 解压 | inflate | 34,238.00 | 22,438.05 | 0.66× | 1/36 |

## 怎样理解这些数字

- 字符串测试读取长度和首尾码元。长文本扫描或编码转换需要另外测量。
- P3 可以把这组固定移位和异或合并成等价运算。15.61 倍只适用于这段特定循环。
- 调色差距不足 0.2%。zlib 测试包含 JNI 调用、内存分配和数据复制。
- 处理器为 Intel Core Ultra 7 270K Plus。OpenBridge 运行在 AOSP Android 16，雷电 14.0.28.0 运行在 Android 14，使用 `libhoudini.so`。每台实例分配 6 个虚拟 CPU，客体可见内存分别约为 2.4 和 5.8 GiB。系统、ART 和调度差异都会影响结果。不能据此预测游戏帧率、应用启动速度或整机性能。

## 样本和计算方法

每组负载在两个环境使用同一份 ARM64 APK。两台 AOSP 实例在 A、B 组之间交换 P2 和 P3 插件，雷电实例保持不变。表格和 CSV 只取 P3 与雷电的 ARM64 记录。短调用每组 30 轮，每个进程先预热 6 批。调色与 zlib 每组 18 轮，先记录首次调用，再预热 3 批。两套测试预热后各计时 11 批。

[计时表](timings.csv)每行对应一项任务的一轮配对测试。`p3_ns_1` 到 `p3_ns_11` 和 `ld_ns_1` 到 `ld_ns_11` 是各批总耗时，单位为纳秒。每次调用的耗时先取 11 批的中位数除以每批调用数，再合并 A、B 两组取中位数。

在本目录运行以下 Python 代码可复算表格。P3 尚未随公开源码或 1.0.0 下载包发布，因此当前可复算统计结果，尚不能用公开版本重跑出同一组开发版成绩。

```python
import csv
from collections import defaultdict
from statistics import median

groups = defaultdict(list)
with open("timings.csv", newline="", encoding="ascii") as f:
    for row in csv.DictReader(f):
        calls = int(row["calls_per_batch"])
        groups[row["test"]].append(tuple(
            median(int(row[f"{key}_ns_{i}"]) for i in range(1, 12)) / calls
            for key in ("p3", "ld")
        ))

for name, pairs in groups.items():
    p3, ld = map(median, zip(*pairs))
    wins = sum(a < b for a, b in pairs)
    print(name, f"{p3:,.2f}", f"{ld:,.2f}", f"{ld / p3:.2f}×", f"{wins}/{len(pairs)}")
```
