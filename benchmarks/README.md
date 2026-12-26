# 1.x ARM64 JNI 跨产品测试方法

OpenBridge 2.0 使用同机原生对照和插件交换。最新结果见[第二阶段测试](PHASE2.md)及[104 种 JNI 传输组合](phase2/transfers.md)。[第一阶段测试](PHASE1.md)记录早期整数优化。下面保留原来的跨产品测量，便于复核。

[对比图](comparison.svg) · [中位数与四分位数](summary.md) · [原始数据](results.json) · [测试工作负载](android/work.c)

这组测试回答一个具体问题。在同一台 x86-64 电脑上，Java 反复调用同一份 ARM64 代码，三种 Android 配置各要花多少时间？测试覆盖五个小函数，未测试真实游戏、图形、长时间功耗、应用兼容率或完整模拟器的资源开销。

本轮使用 [d717732 的源码](https://github.com/wenjinglabs/openbridge/tree/d717732a3452ce6cb0cb96d876e48f8c510b5317/bridge) 构建插件。复现前请按 [构建说明](../docs/BUILD.md) 运行 `./tools/build-art.ps1`。下载页中的 1.0.0 二进制对应[上轮数据](https://github.com/wenjinglabs/openbridge/blob/b93d2e3cf24494d07028e079983eac74213ab480/benchmarks/summary.md)。两轮使用相同的两个 APK，版本间变化来自分开进行的两轮测量，不能排除宿主机负载的影响。

新版本复用 JNI 基础类型检查所需的类引用和小型缓冲区，对齐的数组区域可以直接复制。JIT 识别到成对加载、逐元素加减、写回的特定 NEON 循环时，会一次检查整段地址和执行预算。这里的数组测试恰好使用这种指令序列。其他编译器生成的循环、不同长度、非对齐缓冲区或其他 JNI 接口可能得到不同结果。

## 环境

Windows 11 x64（build 26300），Intel Core Ultra 7 270K Plus。每个实例分配 2 个虚拟 CPU、3072 MiB 内存，屏幕 720 × 1280、320 dpi。两台 Android Emulator 均为 36.6.11.0，采用 WHPX 和软件图形渲染。三台测试实例同时开机，计时任务串行执行。宿主机未锁频，后台任务可能引入波动。

| 图中列名 | 系统与运行环境 | ARM64 应用进程实际映射的库 |
| --- | --- | --- |
| OpenBridge | Android Emulator，Android 16 AOSP x86_64 rev 2，build 13818094，集成 d717732 插件 | `libopenbridge.so` |
| LDPlayer 14 | 雷电模拟器 14.0.28.0，新建的 Android 14 x86_64 实例 | `libhoudini.so` |
| Google APIs | Android Emulator，Android 16 Google APIs x86_64 rev 7，build 13894323 | `libndk_translation.so` |

这是三套实际环境的对照。库名来自系统属性及应用自身的映射记录，具体二进制由 [SHA-256](results.json) 标识。测试没有替换雷电或 Google 镜像自带的库。Android 版本、ART、系统服务、缓存和虚拟化实现均可影响结果。原生 x86-64 对照的进程 PSS 分别为 5.43、16.24 和 4.77 MiB。不能把环境间的差额归因于转译库。

本轮 Google 组波动较大。例如 4 KiB 字节数组的 P25–P75 为 744–1,092 ns，上轮为 620–647 ns。同一组的桥库和测试 APK 哈希均未改变。请结合[完整分布](summary.md)阅读中位数。OpenBridge 本轮的 xorshift 耗时比上轮高约 3.2%，并非每项都比上轮快。

## 测量与校验

[构建脚本](android/build.ps1) 从同一份 C 源码以 Clang `-O2` 分别构建仅含 ARM64 和仅含 x86-64 库的两个 APK。每个 APK 在三台设备上完全相同。每轮启动六个独立进程，覆盖三个环境、两种 ABI。12 轮中每种组合在每个执行位置各出现两次。

- 运行前比对安装包哈希、系统桥属性与库文件。调用编译时按 ISA 返回不同常数的函数，确认运行了预期的机器码。ARM64 进程还要验证对应库已映射。部分系统的原生进程也映射了桥库，仅凭映射无法判断是否执行了 ARM64 代码。
- [Java 驱动](android/Bench.java) 在每个进程中对每项预热 6 批、计时 11 批，每批循环移位调整项目顺序。`System.nanoTime()` 覆盖 Java 循环、JNI 边界和函数体。数组初始化、结果校验与写出数据都在计时区间外。每批检查累积返回值，数组还会逐元素校验。
- 每批总纳秒数除以调用次数，得到平均单次耗时。先取进程内 11 批的中位数，再取 12 个进程的中位数。表中括号是 12 个进程之间的 P25–P75，采用线性插值。保留所有批次。该统计量不描述单次调用的尾延迟。

| 测试 | 每批调用 | 每次调用的工作 |
| --- | ---: | --- |
| Integer add | 65,536 | 两个整数相加，结果传入下一次调用 |
| Xorshift × 256 | 2,048 | 串行执行 256 次 xorshift32，结果传入下一次调用 |
| String access | 16,384 | 获取含空字符、中文及代理对的 UTF-16 字符串长度和字符指针，读取首尾并释放 |
| 4 KiB bytes | 1,025 | JNI Region 读出 4,096 个字节，每个加 3，再全部写回 |
| 4 KiB floats | 1,025 | JNI Region 读出 1,024 个单精度数，每个加 0.25，再全部写回 |

**Load + first JNI** 从已经运行的应用进程调用 `System.loadLibrary` 开始，至第一次 JNI 架构检查返回。实例已启动，安装及试跑在正式测量前完成，未清空系统缓存。桥的初始化可能在计时前完成，也可能延迟到后续调用。

**Process PSS** 使用 [Android Debug.getPss()](https://developer.android.com/reference/android/os/Debug#getPss()) 记录进程按比例分摊共享内存后的占用。加载前记录一次，完成测试、请求 GC 并等待 100 ms 后再记录一次。图中仅展示后一次的中位数，单位 MiB。GC 完成时间没有保证，该读数也不代表峰值。

## 复现

仅重新计算图表需要 Python 3.11 或更高版本，无第三方依赖。在仓库根目录执行 `python benchmarks/chart.py`，它会读取已提交的 JSON 并重新生成 SVG 和统计表。

重新采集需要三台专用的 x86_64 测试实例，配置见上表。请自行准备 Android SDK 镜像和雷电安装环境。OpenBridge 组需要将 [Android 插件](../docs/BUILD.md) 集成到测试用 AOSP 镜像，将 `libopenbridge.so` 放在 `/system/lib64/`，配置以下系统属性并重启。独立插件测试只验证接口，无法代替应用进程测试。

```properties
ro.dalvik.vm.native.bridge=libopenbridge.so
ro.product.cpu.abilist=x86_64,arm64-v8a
ro.product.cpu.abilist64=x86_64,arm64-v8a
ro.dalvik.vm.isa.arm64=x86_64
```

Windows 下使用 PowerShell 7、JDK 17（设置 `JAVA_HOME`）、Python 3.11、Android SDK Platform 36、Build Tools 36.0.0、NDK 28.2.13676358 和 PATH 中的 adb。默认 SDK 路径为 `%LOCALAPPDATA%\Android\Sdk`。构建会在被 Git 忽略的 `build-bench` 下创建本地测试签名，仅用于这两个测试包。不同电脑生成的签名及 APK 哈希会不同。

```powershell
./benchmarks/android/build.ps1
$ob = 'OPENBRIDGE_ADB_SERIAL'
$google = 'GOOGLE_APIS_ADB_SERIAL'
$ldDir = 'PATH_TO_LDPLAYER'
$index = [int](Read-Host 'Dedicated test instance index from ldconsole list2')
foreach ($abi in 'arm','x64') {
    $apk = (Resolve-Path "build-bench/$abi.apk").Path
    adb -s $ob install $apk
    adb -s $google install $apk
    & "$ldDir/ldconsole.exe" installapp --index $index --filename $apk
}
```

确认安装完成后，每种组合先试跑一次。正式采集默认写入 `build-bench/results.json`，新图和表也会生成到该目录。

```powershell
foreach ($abi in 'arm','x64') {
    $cmd = "am instrument -w -r -e samples 2 -e offset 0 dev.openbridge.bench.$abi/ob.Driver"
    adb -s $ob shell $cmd
    adb -s $google shell $cmd
    & "$ldDir/ld.exe" -s $index $cmd
}
python benchmarks/measure.py --openbridge $ob --google $google --ld "$ldDir/ld.exe" --index $index
if ($LASTEXITCODE) { throw 'Benchmark failed' }
python benchmarks/chart.py build-bench/results.json
```

[采集程序](measure.py) 在结果或环境校验失败时停止。原始记录中的 `batch_ns` 是每批总耗时，`calls` 是每批调用数，`offset` 是当轮起始项目偏移。原始记录保留库与 APK 哈希，不保存本机路径、设备序列号或进程 ID。
