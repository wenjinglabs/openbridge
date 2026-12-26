# OpenBridge 文档

| 我想做什么 | 推荐入口 |
| --- | --- |
| 先运行一次 ARM64 加法和 ELF 示例 | [Windows 快速验证](../README.md#一分钟验证) |
| 编译 Windows 工具和 Android 插件 | [环境、构建选项与回归测试](BUILD.md) |
| 确认已发布版本的兼容范围 | [1.0.0 架构与边界](ARCHITECTURE.md) |
| 理解转译、JNI 调用和回退规则 | [2.0 架构设计](OPENBRIDGE-2.md) |
| 查看进度、依赖及验收条件 | [2.0 开发计划](OPENBRIDGE-2-PLAN.md) |
| 查看已合入源码的变化 | [更新记录](../CHANGELOG.md) |

## 如何选择性能报告

- [第二阶段原生对照](../benchmarks/PHASE2.md)比较 P1、P2 和同源 x86-64。先看[安装 APK 的交叉测试](../benchmarks/phase2/summary.md)，再查[不同长度的字符串和数组](../benchmarks/phase2/transfers.md)及[正确性记录](../benchmarks/phase2/validation.md)。
- [第一阶段原生对照](../benchmarks/PHASE1.md)在相同 Android 16 镜像中比较优化版 1.x、P1 和同源 x86-64，适合判断距离原生还有多大差距。[查看分布与原始批次](../benchmarks/phase1/summary.md)或[正确性记录](../benchmarks/phase1/validation.md)。
- [历史跨产品对照](../benchmarks/README.md)比较 1.x、雷电 Houdini 和 Google 的不同运行环境。[历史表格](../benchmarks/summary.md)按当时的环境保留，不能直接与 P1 的时间相减。

检出仓库即可在根目录用 Python 复核两轮报告，无需启动模拟器。

```powershell
python benchmarks/phase2_report.py --check
python benchmarks/phase1_report.py --check
```

[发行版下载](https://github.com/wenjinglabs/openbridge/releases)提供已发布的二进制。开发分支可能包含尚未打包的改动。实验结果以各报告中的源代码提交和插件摘要为准。
