# OpenBridge

**ARM64 → x86-64 dynamic translation, with an Android Native Bridge plugin.** Written in C++20. The Windows command-line tools can execute small AArch64 programs and supported ELF functions without an Android emulator.

[下载 1.0.0](https://github.com/wenjinglabs/openbridge/releases/tag/v1.0.0) · [文档导航](docs/README.md) · [构建与测试](docs/BUILD.md) · [更新记录](CHANGELOG.md) · [Apache-2.0](LICENSE)

OpenBridge 让 x86-64 主机执行一部分 ARM64 用户态代码。Windows 版提供两个命令行工具，Android 版提供 `libopenbridge.so`。本仓库只发布转译引擎、Native Bridge 适配层、测试与示例，不包含模拟器、系统镜像、桌面启动器或设备控制服务。

**适用范围**　1.0.0 是首个开发者发行版。使用自制 ARM64 测试库在 Windows x64 和 Android 16 x86_64 上验证。尚未验证通用 APK、游戏、ARM32 或完整系统库兼容性。只运行可信输入，进程内 JIT 不提供安全沙箱。

## OpenBridge 2.0 开发版与雷电 Houdini 的 8 项实测

在同一台电脑上运行相同的 ARM64 测试包，OpenBridge P3 读取短字符串长度和首尾码元的吞吐是雷电的 **5.40 倍**。4 KiB 字节数组和浮点数组读写分别达到 **2.77 倍**和 **2.95 倍**。这三项各测了 60 轮，每轮 OpenBridge 用时都更短。

[![OpenBridge P3 相对雷电 Houdini 的吞吐。整数加法 6.59 倍，固定移位与异或 15.61 倍，短字符串 5.40 倍，字节数组 2.77 倍，浮点数组 2.95 倍。调色约持平，zlib 压缩 0.17 倍，解压 0.66 倍。](benchmarks/p3-preview/openbridge-vs-ldplayer.png)](benchmarks/p3-preview/README.md)

像素调色基本持平，zlib 压缩和解压仍落后。两边使用不同版本的 Android，结果包含运行时和调度差异，无法推算游戏帧率。**图中测试的是 P3 开发版，公开源码仍在第二阶段，1.0.0 下载包不含 P3 优化。**

[一分钟运行示例](#一分钟验证) · [测试方法和完整表格](benchmarks/p3-preview/README.md) · [下载逐批计时 CSV](benchmarks/p3-preview/timings.csv)

<details>
<summary>OpenBridge 2.0 第二阶段 · 与第一阶段和原生 x86-64 对比</summary>

**短字符串访问耗时下降 41.6%，两项 4 KiB 数组读写分别下降 14.5% 和 8.2%。** 在两台 Android 16 实例间交换[第一阶段](https://github.com/wenjinglabs/openbridge/tree/9171fb6b991441265805cc8ce14131aa2f05df26)与[第二阶段](https://github.com/wenjinglabs/openbridge/tree/205082fce46c7bd16024cc081c9311325ea64900)插件，跑了 40 轮、160 个应用进程。每项都有同源 x86-64 对照。整数循环达到原生吞吐的 **96.3%**，短字符串和两种数组仍为 **38.1%–42.3%**。

![五项 JNI 测试的原生吞吐占比。第二阶段的整数加法为 36.0%，整数循环为 96.3%，短字符串为 42.3%，字节数组为 39.1%，浮点数组为 38.1%。](benchmarks/phase2/throughput.svg)

上图的字符串测试只读长度和首尾码元。另测遍历 4,096 个 UTF-16 码元的滚动哈希，耗时从 39.43 µs 降到 4.30 µs，原生为 2.80 µs。[104 种传输组合和复测结果](benchmarks/phase2/transfers.md)也保留了变慢的项目。

插件增大 7,376 字节。测试结束时应用进程 PSS 中位数增加 82 KiB。以上均为 JNI 微基准，无法推算游戏帧率或整机性能。**下载页的 1.0.0 保持不变。**

[测试方法与结论](benchmarks/PHASE2.md) · [原始数据和开关对照](benchmarks/phase2/summary.md) · [正确性验证](benchmarks/phase2/validation.md) · [第一阶段报告](benchmarks/PHASE1.md) · [架构设计](docs/OPENBRIDGE-2.md) · [开发计划](docs/OPENBRIDGE-2-PLAN.md)

</details>

<details>
<summary>1.x 历史测试 · 与雷电 Houdini 和 Google 的对照</summary>

**在此前的跨产品实测中，OpenBridge 的字符串访问和两项 4 KiB 数组读写耗时均低于雷电 Houdini。** 同一台电脑、同一份 ARM64 APK，三项测试在 12 轮中每轮都得到这个结果。下表给出每次调用的中位耗时，单位为纳秒。这组测试与 2.0 使用的环境不同。

| JNI 操作 | [1.0.0 上轮](https://github.com/wenjinglabs/openbridge/blob/b93d2e3cf24494d07028e079983eac74213ab480/benchmarks/summary.md) | OpenBridge 本轮 | 雷电 Houdini 本轮 | 本轮比雷电少用时 |
| --- | ---: | ---: | ---: | ---: |
| UTF-16 字符串访问 | 599.44 | **322.44** | 379.89 | 15.1% |
| 4 KiB 字节数组读写 | 3,668.81 | **401.73** | 467.17 | 14.0% |
| 4 KiB 浮点数组读写 | 3,710.64 | **406.78** | 479.95 | 15.2% |

本轮使用[优化后的源码 d717732](https://github.com/wenjinglabs/openbridge/commit/d717732a3452ce6cb0cb96d876e48f8c510b5317)。相比上轮，字符串耗时下降约 46%，两项数组耗时均下降约 89%。数组测试用到了本次优化的 NEON 向量循环，其他代码的收益取决于编译器生成的指令。**下载页的 1.0.0 尚未包含这些优化。**

![三组 ARM64 JNI 测试的中位数。OpenBridge、雷电、Google 的字符串访问每次分别耗时 322、380、1127 纳秒，字节数组读写为 402、467、1003 纳秒。](benchmarks/comparison.svg)

**读图方式**　每行从零开始，横向比较，越短越好。前五行是每次 JNI 调用的耗时，最后两行是加载测试库并首次调用的耗时、测试结束时整个应用进程的内存占用（PSS）。

雷电 14 使用 Android 14 和 `libhoudini.so`，OpenBridge 与 Google 的 `libndk_translation.so` 分别运行在 Android 16 的 AOSP 和 Google APIs 镜像上。系统镜像、运行时和虚拟化环境都会影响结果。这些数字无法单独衡量引擎内存，也不能推算游戏帧率、应用启动速度或兼容性。

[测试方法与复现步骤](benchmarks/README.md) · [完整数据与原生 x86-64 对照](benchmarks/summary.md) · [原始记录](benchmarks/results.json)

</details>

## 一分钟验证

下载 `OpenBridge-1.0.0-windows-x64.zip`，解压后在该目录打开 PowerShell。需要 x64 Visual C++ 运行库。可先用 `Get-FileHash` 和发行页的 `SHA256SUMS.txt` 核对文件。

```powershell
$r = ./ob-run.exe add.bin 14 15 | ConvertFrom-Json
$r.x[0]
# 0x000000000000002a
```

寄存器参数按十六进制解析。[示例](examples/add.S) 计算 20 + 21 + 1，返回十进制 42。工具会比较解释器和 JIT 的寄存器结果。

再运行一个真实的 [ARM64 ELF 函数](examples/array.c)，对三个整数分别加 4 并求和。

```powershell
./ob-func.exe libob.so --exports
$r = ./ob-func.exe libob.so --symbol transform --data values.bin 20000 3 4 | ConvertFrom-Json
$r.x[0]
# 0x0000000000000012
$r.data_hex
# 050000000600000007000000
```

`20000` 表示客体数据地址 0x20000。输入数组 1、2、3 被更新为 5、6、7，返回值为 18。JSON 同时给出寄存器、步数和翻译统计。

## 工程入口

| 入口 | 用途 |
| --- | --- |
| [ob-run](bridge/cli.cpp) | 直线指令块，解释器和 x86-64 JIT 逐寄存器比较 |
| [ob-func](bridge/function_cli.cpp) | 执行函数、查看 ELF 导出、传参、设置执行预算和查看向量结果 |
| [C++ API](bridge/process.hpp) | 在同一客体进程里复用模块、堆、TLS 与缓存 |
| [Android 插件](bridge/android/native_bridge.cpp) | 通过 NativeBridgeItf v8 接入 ART，支持部分 JNI 与 AAPCS64 |
| [构建与验证](docs/BUILD.md) | Windows 构建、Android 插件、生命周期测试、独立参考对照 |

## 从源码构建

在能找到 CMake 和 Ninja 的 Visual Studio x64 开发者终端运行以下命令。仅测试 Windows 核心无需 Android SDK。

```powershell
cmake -S . -B build-host -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-host
ctest --test-dir build-host --output-on-failure
```

要生成完整示例和 Android 插件，请按 [构建说明](docs/BUILD.md) 运行脚本。脚本另用 build、build-android 和 build-art 目录。

## License

OpenBridge is distributed under the [Apache License, Version 2.0](LICENSE). See [NOTICE](NOTICE) for component and binary distribution notes.

## Acknowledgements · 致谢

Thanks to Cloudflare, Inc. for the credits we received through [Cloudflare for Startups](https://www.cloudflare.com/startups/). We use Cloudflare to protect our web tools.

感谢 Cloudflare 创业计划提供的云服务额度，以及 Cloudflare 对我们在线工具网站的防护。

<a href="https://www.cloudflare.com/startups/"><img src="./docs/assets/cloudflare-web-badge.png" width="160" alt="Our web tools are protected by Cloudflare"></a>
