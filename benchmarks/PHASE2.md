# OpenBridge 2.0 第二阶段 · 字符串和数组离原生还有多远

[主测试与完整分布](phase2/summary.md) · [104 种长度与操作组合](phase2/transfers.md) · [正确性与回退验证](phase2/validation.md) · [架构](../docs/OPENBRIDGE-2.md) · [计划](../docs/OPENBRIDGE-2-PLAN.md) · [第一阶段](PHASE1.md)

## 安装 APK 后的表现

![两台 Android 16 实例交换插件后各自与同源原生的对比](phase2/throughput.svg)

**短字符串的收益最大。** 两台实例互换插件，两组各 20 轮，P2 每轮都快于 P1。每次读取长度和首尾字符从 342.19 ns 降至 199.67 ns，耗时下降 41.6%。同机原生为 84.43 ns，转译仍需原生的 2.36 倍时间。

| 操作 | P1 耗时，ns | P2 耗时，ns | 同机原生，ns | P2 耗时 / 原生 | P2 快于 P1 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 整数加法 | 41.55 | 40.16 | 14.47 | 2.78× | 24/40 |
| 整数循环 × 256 | 299.94 | 299.33 | 288.24 | 1.04× | 22/40 |
| 短字符串 | 342.19 | 199.67 | 84.43 | 2.36× | 40/40 |
| 4 KiB 字节数组 | 391.41 | 334.60 | 130.77 | 2.56× | 37/40 |
| 4 KiB 浮点数组 | 365.86 | 335.94 | 128.10 | 2.62× | 36/40 |

字节数组耗时下降 14.5%，浮点数组下降 8.2%。两个方向的结果都支持提速，但幅度不同。字节数组在互换前后分别下降 19.6% 和 12.4%，浮点数组分别下降 12.0% 和 5.5%。两项整数负载的变化方向随实例交换反转，尚无证据表明 P2 进一步提高了整数性能。

**距离原生还有多远。** 五项中，只有 256 轮整数循环达到 95% 的吞吐目标。每次整数加法额外耗时仅 25.69 ns，但原生调用本身很短，折算后吞吐量只有原生的 36.0%。这些微基准只能回答对应函数的耗时问题。没有重测 Houdini、Google 转译器、真实游戏帧率、整机功耗或兼容率。

| 成本 | P1 | P2 | 如何理解 |
| --- | ---: | ---: | --- |
| 插件大小 | 956,824 B | 964,200 B | 增加 7,376 B，约 0.77% |
| 结束时应用进程 PSS | 6,329 KiB | 6,411 KiB | 中位数增加 82 KiB，不能把进程差额完全归因于插件 |
| 测试库加载至首次调用返回 | 399.23 µs | 370.67 µs | 两组四分位范围重叠，文件缓存也可能已热，暂不认定冷启动提速 |

## 长文本、数组借用和限制

[独立 ART 测量](phase2/summary.md)将接入成本和遍历成本分开。下表各项都包含一次完整的 Java 往返，单位为微秒。输入长度按 UTF-16 码元计。

| 操作 | 长度 | P1 | P2 | 原生 | P1 耗时 / P2 耗时 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 修改版 UTF-8 长度查询及编码 | 4,096 | 31.88 | 5.41 | 4.61 | 5.89× |
| 全文滚动哈希 | 4,096 | 39.43 | 4.30 | 2.80 | 9.17× |
| 全文滚动哈希 | 65,536 | 642.16 | 65.41 | 36.60 | 9.82× |
| 混合文本，只读首尾和长度 | 65,536 | 44.25 | 0.33 | 0.06 | 132.98× |

读首尾时，P2 可以直接使用 ART 借出的只读字符区，省去桥内的整串复制。这里的 132.98 倍仅适用于这项访问。实际逐字扫描 4,096 个码元时，P2 仍需原生的 1.54 倍时间。ASCII、混合文本及不同 ART 实现可能走不同的复制路径。

大数组仍是明显短板。借用 65,536 字节数组后只读中点再释放，P2 需 1,428.82 ns，同机原生仅需 69.41 ns。修改中点并写回时分别为 2,312.08 ns 和 69.55 ns。OpenBridge 仍为可写数组制作完整副本，复用缓冲区只能减少分配成本。每个库最多保留一个备用缓冲区，容量上限从 4 KiB 提到 128 KiB。

## 哪些改动起了作用

- [20 轮主负载开关对照](phase2/summary.md)中，单独关闭按需浮点环境后，短字符串从 203.70 ns 回到 344.00 ns，字节和浮点数组从 346.54 / 349.10 ns 变为 404.87 / 403.08 ns。原实现会为同一段代码中其他函数的浮点操作反复切换环境。
- [14 轮传输开关对照](phase2/transfers.md)中，关闭访存窗口后，4,096 个码元全文扫描从 4.76 µs 变为 37.13 µs。关闭长字符串只读借用后，65,536 个混合码元的首尾访问从 0.32 µs 变为 2.24 µs。关闭缓冲复用优化后，65,536 字节的单次只读借用从 1.41 µs 变为 2.71 µs。
- 单独开关只能估计对应路径的影响。各构建的代码布局、ART 内部存储和调度条件均有差异，多个开关的收益不能相加。`fallback` 同时关闭五项优化，保留公共结构变化。精确回退需要换回 P1 插件。

## 哪些项目变慢了

主对照的 104 种组合里有 7 种中位耗时上升。空文本、单个码元的 UTF-16 区间复制和偏移一字节的 4,095 字节区间读写分别慢 7.4%、9.6%、11.1%。额外[复测 78 轮](phase2/transfers.md)后，这三项差距分别缩至 0.2%、2.9% 和 3.4%。

复测里有 93 种组合的中位耗时下降，另外 11 种上升。最大回退是 32 字节偏移读写，从 220.71 ns 到 232.91 ns，慢 5.5%。逐轮配对后的中位回退为 0.6%，P2 在 78 轮中快了 35 轮。短区间仍有波动，不能认定每种长度都有提速。4,096 码元的全文哈希复测从 37.49 µs 降到 4.13 µs。两轮结果均保留，不挑选较快数字替代主对照。

## 测了什么

### 安装 APK 后的主测试

[第一阶段](https://github.com/wenjinglabs/openbridge/tree/9171fb6b991441265805cc8ce14131aa2f05df26)和[第二阶段](https://github.com/wenjinglabs/openbridge/tree/205082fce46c7bd16024cc081c9311325ea64900)分别记为 P1 和 P2。两者在本轮从头计时。原生对照是同一 Android 环境下运行的 x86-64 版本。两份已签名 APK 和 P1 插件与[第一阶段报告](PHASE1.md)的文件摘要完全一致，本轮没有修改主测试的负载。

- 环境为 Windows 11 x64，Intel Core Ultra 7 270K Plus。两台临时 Android Emulator 37.3.10 实例使用 WHPX、软件图形、2 vCPU、2048 MiB、720 × 1280、320 dpi。系统为 Android 16 AOSP x86_64，API 36，build 13818094。宿主未锁频，其他任务和调度会影响结果。
- [APK 驱动](phase1_apk.py)串行测试。先由 A 运行 P1，B 运行 P2。20 轮后互换插件并重启，再测 20 轮。每轮在每台实例启动一个 ARM64 和一个 x86-64 应用进程，共 160 个进程。检查安装包、插件摘要、ABI、实际映射和进程是否复用。原生对照不加载转译插件。顺序和工作负载的起点交替变化。
- [同源 C 函数](android/work.c)各用 NDK 28.2.13676358 编成 ARM64 和 x86-64。[Java 计时器](android/Bench.java)每进程预热 6 批，测量 11 批。每批整数加法 65,536 次、256 轮 xorshift 循环 2,048 次、字符串 16,384 次、两种数组各 1,025 次。计时包括 Java 循环及往返 JNI。准备与结果校验单独进行。
- 短字符串含 NUL、中文和代理对，共 26 个 UTF-16 码元。方法取长度、首尾码元并释放。两种数组都经过区间读、逐元素加法、区间写回，逐项检查结果。每次处理 4,096 个字节或 1,024 个单精度浮点数。
- 每批总耗时除以调用数，先取进程内中位数，再取各进程中位数。耗时下降为 `1 − P2 / P1`，原生吞吐占比为 `同机原生耗时 / 转译耗时`，计算时使用未舍入值。[分布表](phase2/summary.md)同时列出 P25–P75、交换前后结果和同轮更快次数。加载只计 `System.loadLibrary` 与首次架构检查。进程 PSS 在请求 GC 后约 100 ms 读取，包含 Java 堆、ART 及共享页分摊。

### 独立 ART 与长度测试

在另一台未设系统桥的同版 AOSP 测试机上，逐进程选择插件，用 `taskset 2` 绑定第二个虚拟 CPU。进程按轮换和反向顺序串行执行。此处的 PSS 来自 `smaps_rollup`。[独立入口](android/Standalone.java)复用原 APK 的 `Bench.batch`，跑 30 轮主负载和 20 轮开关对照。该模式与安装版的启动和调度不同，结果单列。

[传输测试](transfer.py)使用[独立 C 函数](android/transfer.c)与 [Java 校验](android/Transfer.java)，覆盖 0、1、15、16、31、32、4095、4096、4097、16383、16384、16385、65536 共 13 种长度。因修改版 UTF-8 限制及客体栈容量，部分操作只测至 4096 或 4097，共 104 种组合。每进程预热 4 批。主对照 18 轮、每项 7 批，开关对照 14 轮、每项 5 批。随后再跑 78 轮独立复测，完整覆盖 13 个长度起点和 6 种进程顺序。4 MiB 附近另外检查正确性，不计入性能数字。

| 名称 | 每次调用包含的工作 |
| --- | --- |
| `chars` / `ascii` | 分别用混合文本和纯 ASCII 文本，获取 UTF-16 长度与字符区，读取首尾并释放。混合文本循环包含 NUL、U+07FF、U+0800 和中文 |
| `scan` | 遍历每个 UTF-16 码元，按 31 倍滚动累加。与 Java `String.hashCode()` 核对 |
| `utf` / `text` | 前者查询修改版 UTF-8 长度、编码、核对末尾零字节并释放。后者用 `GetStringRegion` 复制 UTF-16 区间后检查首尾 |
| `region` | 从偏移 1 开始读字节区间，写入带 1 字节偏移的栈缓冲区，翻转中间字节的最低位后整段写回 |
| `read` / `write` / `repeat` | 借用字节数组，分别执行只读中点并放弃、翻转中点并写回、两次借用并各读一次中点。每批后逐字节校验 |

## 复核与重跑

只检查仓库内的两轮汇总，可在根目录用 Python 3.11 或更高版本执行下列命令。无需 Android SDK。

```powershell
python benchmarks/phase1_report.py --check
python benchmarks/phase2_report.py --check
```

重新实测需要[构建环境](../docs/BUILD.md)、PowerShell 7、JDK 17、Android SDK 36、Build Tools 36.0.0 和 adb。设置 `JAVA_HOME` 并把 platform-tools 加入 PATH。使用干净的构建目录，从含测量脚本的主工作树执行下列命令。已有两份对应源码时可跳过创建工作树。

```powershell
git worktree add --detach ../openbridge-phase1 9171fb6
git worktree add --detach ../openbridge-phase2 205082f
./tools/build-art.ps1
./benchmarks/build-phase2.ps1 -PreviousSource ../openbridge-phase1 -CandidateSource ../openbridge-phase2 -Targets previous,candidate,no-text,no-buffers,no-char-leases,no-loans,no-lazy-fp,fallback
./benchmarks/android/build.ps1
./benchmarks/android/standalone.ps1
./benchmarks/android/transfer.ps1
$bin = "build-bench/phase2-bin"
$out = "build-bench/phase2"
New-Item -ItemType Directory -Force $out | Out-Null
```

用本地测试实例的 adb 序列号设置 `$a`、`$b`、`$stock`。A 和 B 需要相同的 Android 16 AOSP x86_64 镜像，各预先集成一种系统桥。开始时 A 对应 `previous.so`，B 对应 `candidate.so`，系统内均命名为 `libopenbridge.so`。测量脚本只核对系统插件，不会替换它。独立 ART 使用未启用系统桥的 `$stock`，需要至少两个 vCPU 和支持 Native Bridge 测试入口的 `dalvikvm64`。只做独立测试时可跳过下面的 APK 安装与交换步骤。

```powershell
foreach ($device in $a,$b) {
    foreach ($abi in 'arm','x64') {
        adb -s $device install -r -t --no-incremental "build-bench/$abi.apk"
        if ($LASTEXITCODE) { throw 'Test APK install failed' }
    }
}
python benchmarks/phase1_apk.py --previous-serial $a --candidate-serial $b --previous "$bin/previous.so" --candidate "$bin/candidate.so" --rounds 20 --output "$out/apk-a.json"
```

在两台专用测试实例间交换插件并重启，确认系统就绪后运行第二组。

```powershell
python benchmarks/phase1_apk.py --previous-serial $b --candidate-serial $a --previous "$bin/previous.so" --candidate "$bin/candidate.so" --rounds 20 --output "$out/apk-b.json"
```

在独立实例执行以下命令。两个开关组内的 `--extra` 顺序决定表格列名，请保持顺序。前两条先验证 CheckJNI，正式计时命令关闭检查模式。

```powershell
$pair = @('--serial', $stock, '--previous', "$bin/previous.so", '--candidate', "$bin/candidate.so")
$all = @('--extra', "$bin/no-text.so", '--extra', "$bin/no-buffers.so", '--extra', "$bin/no-char-leases.so", '--extra', "$bin/no-loans.so", '--extra', "$bin/no-lazy-fp.so", '--extra', "$bin/fallback.so")
python benchmarks/transfer.py @pair @all --check-jni --rounds 1 --samples 2 --output "$out/check-transfer.json"
python benchmarks/phase1.py @pair @all --check-jni --rounds 1 --samples 2 --output "$out/check-main.json"
python benchmarks/phase1.py @pair --rounds 30 --output "$out/isolated.json"
python benchmarks/phase1.py @pair --extra "$bin/no-lazy-fp.so" --extra "$bin/fallback.so" --rounds 20 --output "$out/switches.json"
python benchmarks/transfer.py @pair --rounds 18 --output "$out/transfer.json"
python benchmarks/transfer.py @pair --samples 5 --extra "$bin/no-text.so" --extra "$bin/no-buffers.so" --extra "$bin/no-char-leases.so" --extra "$bin/no-loans.so" --rounds 14 --output "$out/transfer-switches.json"
python benchmarks/transfer.py @pair --rounds 78 --output "$out/repeat.json"
```

七组正式数据全部齐全后生成图表。

```powershell
python benchmarks/phase2_report.py $out
python benchmarks/phase2_report.py $out --check
```

本地测试密钥与构建路径会影响 APK 签名和 ELF Build ID。同一次实验始终使用相同文件。发布的 JSON 仅记录环境参数、摘要、校验标记和测量数据，不附设备序列号、签名密钥、进程号或宿主机目录。
