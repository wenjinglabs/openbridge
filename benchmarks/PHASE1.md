# OpenBridge 2.0 第一阶段 · 离原生还有多远

[实测分布与原始批次](phase1/summary.md) · [正确性验证](phase1/validation.md) · [架构](../docs/OPENBRIDGE-2.md) · [开发计划](../docs/OPENBRIDGE-2-PLAN.md) · [早期跨产品测试](README.md)

## 先看结果

![同一台机器上运行的 ARM64 和原生 x86-64 APK](phase1/throughput.svg)

整数加法从 168.08 ns 降到 41.78 ns。原生只需 14.44 ns，因此加法仍需约 2.89 倍时间。把每次 JNI 调用中的工作扩大到 256 次整数迭代，候选版需 302.06 ns，原生需 290.41 ns。这个循环达到原生吞吐量的 **96.1%**，两项整数负载都在 40 轮中逐轮快于旧版。

字符串达到原生吞吐的 24.3%，两项 4 KiB 数组分别为 33.4% 和 34.7%。字节数组的两次交叉测试差异较大，候选版在交换前仅快了 7/20 轮，交换后快了 20/20 轮。合并中位耗时下降 3.5%，暂不认定有稳定的提速。浮点数组快了 37/40 轮，字符串快了 34/40 轮。

| 额外成本 | 优化版 1.x | 候选版 | 解读 |
| --- | ---: | ---: | --- |
| 插件文件 | 941,528 B | 956,824 B | 增加 15,296 B，约 1.6% |
| 结束时应用 PSS | 6,345.5 KiB | 6,398 KiB | 相差 52.5 KiB，包含 ART、Java 堆及共享页分摊 |
| 测试库加载至首次调用返回 | 467.50 µs | 450.52 µs | 两组四分位范围重叠，无法确认冷加载改善 |

本轮没有重新测试 Houdini 或 Google 的翻译器。旧版指 f3cc6a0 工作树中已有字符串及向量优化的 1.x 插件。它与下载页最初的 1.0.0 有差异。各项独立计量，没有合成百分比。结果不能直接推算帧率、整机内存、应用启动速度、兼容率或任意计算任务。

## 实验设计

- Windows 11 x64，Intel Core Ultra 7 270K Plus。两台临时 Android Emulator 37.3.10 实例使用 WHPX、软件图形、2 vCPU、2048 MiB、720 × 1280、320 dpi。同一份 Android 16 AOSP x86_64，API 36，build 13818094。宿主未锁频，存在其他工作负载。交叉测试可以降低固定实例差异，无法消除调度和内存压力。
- 主测试由 [APK 驱动](phase1_apk.py) 串行执行。同一份 [C 源码](android/work.c) 用 NDK 28.2.13676358 分别编译成 arm64-v8a 和 x86_64。两个 APK 的 Java 字节码一致，使用和上轮相同的已签名文件。[Java 计时器](android/Bench.java) 把调用循环、跨 JNI 和原生函数计入耗时，初始化和结果校验在计时区外。数组逐元素检查写回，字符串包含 NUL、中文和代理对。
- 在每台实例上安装两个 APK。第一组 20 轮由 A 跑旧版、B 跑候选版，再交换插件、重启并核对哈希，执行第二组 20 轮。每轮四种组合各启动一个新进程，轮换执行顺序和负载起点。验证加载的库、ABI、插件映射、进程是否复用、调用次数、累积值及每项 11 批计时。两个原生对照在各自的机器上运行，均未映射翻译插件。
- 每个进程预热 6 批，每项再计时 11 批。每批调用加法 65,536 次、整数循环 2,048 次、字符串 16,384 次、两种数组各 1,025 次。循环每次做 256 轮 xorshift。字符串读取 UTF-16 长度和首尾码元。数组在 Java 和客体栈间各复制一次，再做逐元素变换和校验。
- 单次耗时取每批总时间除以调用数，再依次取进程内和进程间中位数。耗时降低比例为 `1 − 候选 / 旧版`，原生吞吐占比为 `同机原生 / 候选`。倍数与差值按未舍入数据计算。PSS 读取于主动 GC 后约 100 ms。加载测试仅覆盖 `System.loadLibrary` 和第一次架构方法调用，文件缓存可能已热。
- [独立 ART 验证](phase1.py) 在另一台未配置系统桥的同版本 Android 测试机逐进程选择插件，固定在第二个虚拟 CPU，重复 30 轮。它复用 APK 的 `Bench.batch`，入口换成 [Standalone](android/Standalone.java)，通过反射调用架构检查，采用 `smaps_rollup` 读取 PSS。其启动环境不同，数据单列。

## 哪些改动起了作用

[20 轮构建开关对照](phase1/summary.md) 中，只关闭寄存器入口，加法从 42.40 ns 回到 118.99 ns，循环从 361.92 ns 回到 488.94 ns。只关闭短参数计划，字节和浮点数组从 406.97 / 402.87 ns 变为 423.96 / 429.11 ns。各变体的代码布局不同，存在噪声，不能据此给单个内部操作指定精确耗时。例如关闭整数入口后字符串反而快了一些，但该入口不会接管含对象参数的方法。

计时插桩在正式构建中关闭。另用关闭寄存器入口的诊断构建抽样 10 轮。每次字符串有 3 次服务调用，数组各 2 次。服务在执行段中占用明显时间，还要处理访问检查、客体栈和提交。本次不移除检查。后续优先测量这些开销与数据尺寸的关系，再分开评估复制、访存窗口和往返调度。

## 复核和重跑

只核对仓库里的原始数据、汇总表和图，使用 Python 3.11 或更高版本即可。

```powershell
python benchmarks/phase1_report.py --check
```

重新实测需要 [构建环境](../docs/BUILD.md)、JDK 17、Android SDK 36、Build Tools 36.0.0 和可用的 adb。选择本地测试用的 Android 16 x86_64 实例。下列脚本不会切换系统桥。不要用日常使用的设备替换系统库。

在干净的源码目录中分别检出[旧版 f3cc6a0](https://github.com/wenjinglabs/openbridge/tree/f3cc6a0e54d701620584596d38dee484f8f39a62)和[候选版 9171fb6](https://github.com/wenjinglabs/openbridge/tree/9171fb6b991441265805cc8ce14131aa2f05df26)。已有对应目录时可直接传入路径。下列命令从含有测量脚本的主工作树运行。两个历史工作树仅用作 CMake 的输入。

```powershell
git worktree add --detach ../openbridge-baseline f3cc6a0
git worktree add --detach ../openbridge-phase1 9171fb6
./tools/build-art.ps1
./benchmarks/build-phase1.ps1 -PreviousSource ../openbridge-baseline -CandidateSource ../openbridge-phase1 -Targets previous,candidate,no-leaves,no-plan,diagnostic
./benchmarks/android/build.ps1
./benchmarks/android/standalone.ps1
$bin = "build-bench/phase1-bin"
$out = "build-bench/phase1"
New-Item -ItemType Directory -Force $out | Out-Null
```

本地重签名会改变 APK 哈希。整组对照只生成一次 APK，所有设备使用相同文件。不同构建目录也可能改变 ELF 的 Build ID。本轮用独立目录复编了五种插件，逐字节对比只有 `.note.gnu.build-id` 的 20 字节标识不同。测试仍严格核对本轮使用的完整二进制文件哈希。

两个系统桥实例由测试者所在的 Android 实验环境准备。A 与 B 分别配置旧版和候选版，使用同版本 AOSP 镜像。在 PowerShell 中将 `$a`、`$b` 和 `$stock` 设为对应测试机的 adb 序列号。

```powershell
foreach ($device in $a,$b) {
    foreach ($abi in 'arm','x64') {
        adb -s $device install -r -t --no-incremental "build-bench/$abi.apk"
        if ($LASTEXITCODE) { throw 'Test APK install failed' }
    }
}
python benchmarks/phase1_apk.py --previous-serial $a --candidate-serial $b --previous "$bin/previous.so" --candidate "$bin/candidate.so" --output "$out/apk-a.json"
```

交换 A、B 两个系统桥实例的插件并重启。脚本会检查系统插件哈希是否与指定文件一致。下一组命令也会在独立的原生 AOSP 测试机上验证各个构建选项。该测试机至少需要两个 vCPU 和支持 Native Bridge 测试入口的 `dalvikvm64`。

```powershell
python benchmarks/phase1_apk.py --previous-serial $b --candidate-serial $a --previous "$bin/previous.so" --candidate "$bin/candidate.so" --output "$out/apk-b.json"
$pair = @('--serial', $stock, '--previous', "$bin/previous.so")
python benchmarks/phase1.py @pair --candidate "$bin/candidate.so" --rounds 30 --output "$out/isolated.json"
python benchmarks/phase1.py @pair --candidate "$bin/candidate.so" --extra "$bin/no-leaves.so" --extra "$bin/no-plan.so" --rounds 20 --output "$out/switches.json"
python benchmarks/phase1.py @pair --candidate "$bin/diagnostic.so" --rounds 10 --profile --output "$out/diagnostic.json"
python benchmarks/phase1_report.py $out
python benchmarks/phase1_report.py $out --check
```

结果保存在 `build-bench/phase1`。若某条命令失败，先排除环境或结果不一致再重跑。仓库的五个 JSON 仅保留环境参数、哈希和计时数字，不含测试机序列号、进程号、签名密钥或主机目录。
