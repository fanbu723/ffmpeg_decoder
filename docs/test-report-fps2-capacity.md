# 测试报告：target_fps=2 下三档 decode_mode 并发容量与每芯片/官方规格

- 报告日期：2026-12-15
- 结论：**PASS**（范围见 §2；未覆盖项见 §9）
- 被测版本：`ascend-ffmpeg` 分支，解码核心 `c2cfd30`、py 稀疏限速修复 `8408e2f`（后续 `0d86cf9`/`cdd95a4` 仅测试脚本/文档，无解码行为变化）
- 报告人 / 执行人：项目开发（本地实跑）
- 关联变更 / 任务：昇腾解码优化（出帧完整性修复 + 解复用层稀疏解码）的容量验证
- 脱敏说明：本报告不包含真实 RTSP 地址、账号口令、私有 IP 或个人绝对路径，相关处均以占位符表示。

## 1. 摘要

- 一句话结论：在给定真实 RTSP 源（1080p25 H.265）上、`target_fps=2` 时，`decode_mode` 三档并发上限**一致**，瓶颈是**源端 RTSP 会话数**而非解码模式或芯片；三颗 310P3 行为一致（单芯可稳定保持 ≥72 路硬解）；官方单芯解码约 128 路 1080P@30fps（Pro SKU）/ 80 路（Atlas 300V）。
- 关键统计：通过 **10** / 失败 **0** / 跳过 **2**（共 12 项）。测试过程中发现并修复 1 个缺陷（F-01，最终复测通过）。
- 阻塞与未覆盖摘要：无阻塞；未覆盖纯 NPU 上限（>77 路）与端到端延迟/实时性（见 §7、§9）。

## 2. 范围与版本

- 被测对象：`py_videodec.RtspDecoder`（`libvideodec-c++.so` + py 模块），容量测试脚本 `test/capacity_modes.py`。
- 命名说明：测试执行时模块文件名为 `py_ascend_decoder.so`，此后统一更名为 `py_videodec.so`（C++ 库 `libvideodec-c++.so`），行为一致。
- 版本 / 提交：分支 `ascend-ffmpeg`；解码核心 `c2cfd30`；py 稀疏限速修复 `8408e2f`；测试脚本 `0d86cf9`；FFmpeg-Ascend n4.4.1（libavcodec 58.134.100，官方补丁）。
- 本次范围：`target_fps=2`，`decode_mode=0/1/2`，3 个 device（310P3×3），真实 RTSP 源，阶梯“开一路保一路”（不释放），统计硬解/软解/出帧/每 device 分布，并核对官方解码规格。
- 不在范围：纯 NPU 上限上探（>77 路）、端到端延迟/积压、长期 soak、非 1080p25 H.265 码流、软解容量。

## 3. 环境

| 项 | 值 |
|---|---|
| OS / 架构 | Ubuntu 20.04.5 LTS，Linux 5.4.0-216，aarch64（Ascend 平台） |
| 运行时 / 依赖版本 | Python 3.8.10；numpy 1.24.4；CANN 8.3.RC1（8.3.0.1.200）；FFmpeg-Ascend n4.4.1（libavcodec 58.134.100）；npu-smi 25.3.rc1 |
| 配置 / 夹具 / 数据 | `target_fps=2`；每 device 递增 `channel_id`；源为 16 条真实 RTSP（已脱敏）：H.265 1920×1080@25fps、GOP≈1s；混合集 = 5 条局域网频道 + 11 条公网频道 |
| 外部服务 / 设备 | 3× Ascend 310P3：`device0/1` 位于 Atlas 300I Duo（2 芯/卡，约 44GB/芯）；`device2` 位于 Atlas 300V（单芯，约 21GB） |

## 4. 基线

- 基线来源：**无基线**（此前无同口径容量数据）。
- 基线结果：N/A。
- 与本次对比：无历史对比；本次仅证明**当前状态**，不证明无回归。解码正确性相关修复（0 帧/丢包等）另见对应提交，不在本报告范围。

## 5. 命令与结果

**统一前置**（执行目录：仓库根目录；需已 `bash build.sh py` 生成 `build/py_ascend_decoder.so`）：

```bash
export LD_LIBRARY_PATH="$PWD/temp/ffmpeg/build/ffmpeg-ascend/lib:<ASCEND_TOOLKIT>/lib64:<ASCEND_TOOLKIT>/runtime/lib64:${LD_LIBRARY_PATH:-}"
```

> `<urls-file>`、`<single-lan-url-file>`、`<mixed-urls-file>` 为脱敏后的源清单；`<single-lan-url-file>` 为同一局域网频道重复若干行，`<mixed-urls-file>` 为 5 局域网频道×12 + 11 公网频道×2。命令其余部分可直接复跑。

| # | 命令 | 结果 | 统计（通过/失败/跳过） | 证据 |
|---|---|---|---|---|
| C1 | `python3 test/capacity_modes.py --urls-file <urls-file> --mode 0 --target-fps 2 --devices 0,1,2 --levels 12,24,36,48 --settle 3 --measure 5` | PASS | 4/0/0 | 证据 A·mode0 |
| C2 | 同上，`--mode 1` | PASS | 4/0/0 | 证据 A·mode1 |
| C3 | 同上，`--mode 2` | PASS | 4/0/0 | 证据 A·mode2 |
| C4 | `python3 test/capacity_modes.py --urls-file <single-lan-url-file> --mode 0 --target-fps 2 --devices 0,1,2 --levels 16,24,32,48,60,72 --settle 3 --measure 5` | PASS | 6/0/0 | 证据 B |
| C5 | `python3 test/capacity_modes.py --urls-file <single-lan-url-file> --mode 2 --target-fps 2 --devices 0,1,2 --levels 48,60,72 --settle 3 --measure 6` | PASS | 3/0/0 | 证据 C |
| C6 | `python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode {0,1,2} --target-fps 2 --devices 0,1,2 --levels 79 --settle 3 --measure 6` | PASS | 3/0/0 | 证据 D |
| C7 | `python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode 0 --target-fps 2 --devices 0,1,2 --channel-base 100 --levels 79 --settle 3 --measure 6` | PASS | 1/0/0 | 证据 E |
| C8 | `python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode 0 --target-fps 2 --devices 0 --levels 24,28,32,36,40,48,56,64,72 --settle 3 --measure 5`（及 `--channel-base 100` 变体） | PASS | 9/0/0 | 证据 F·dev0 |
| C9 | `python3 test/capacity_modes.py ... --devices 1 --levels 24,32` 与 `--devices 2 --levels 24,28,32,36`（含 `--channel-base 100` 复测） | PASS | 6/0/0 | 证据 F·dev1/dev2 |
| C10 | 稀疏限速修复复测：py `decode_mode=2` 单路/多路测 `decode_frame` 出帧率 | PASS | 2/0/0 | 证据 A·mode2（修复后） |
| C11 | 纯 NPU 上限（>77 路）上探 | SKIP | 0/0/1 | 见 §7 |
| C12 | 端到端延迟 / 高负载实时性 | SKIP | 0/0/1 | 见 §7 |

**关键结果摘录**

- 16 条真实源三档（levels 12→48）：mode0/1 在 36 路起源端报 `SETUP 500`，活跃约 31→36；mode2 同口径活跃约 33→38，平均出帧 2.7–2.85fps（修复限速后）。
- 混合源 @79 路三档：均 **77 活跃 / 74 硬解 / 3 软解回退**，稳定 77；平均出帧 mode0=2.25、mode1=2.19、mode2=3.23fps。
- 干净 channel（`--channel-base 100`）@79 路：**79 活跃 / 79 硬解 / 0 回退**（dev0 27、dev1 26、dev2 26）。
- 单芯片 dev0：24→72 路全部硬解、0 回退（受源端会话上限，未触芯片上限）。
- 单芯片 dev1（channel 0 起）：恒定少 3 路硬解；`--channel-base 100` 后 24/32 路全硬解 → 泄漏而非芯片差异（见 F-02）。

## 6. 失败与异常

> 说明：以下为测试中观察到的缺陷/环境异常；**无未解决的范围内失败**。

### F-01：稀疏模式出帧率低于 target_fps（已修复）

- 分类：预存（新特性缺陷，本次测试发现，已修复）
- 用例 / 范围：`decode_mode=2`、`target_fps=2`、GOP≈1s 的真实流
- 期望 vs 实际：期望 ≥2fps；实际约 1fps
- 复现命令：`python3 test/capacity_modes.py --urls-file <urls-file> --mode 2 --target-fps 2 --devices 0,1,2 --levels 12 --settle 3 --measure 5`
- 证据：证据 A·mode2（修复前为低帧率；修复后 `cap_mode2b` 为 2.7–2.85fps）
- 初步原因：稀疏帧按 GOP 突发到达，叠加 py worker 固定最小间隔限速，砍掉同一突发的第 2/3 帧
- 影响与处理：已修复（`8408e2f`：稀疏模式关闭 worker 限速），复测 ≥ target_fps，最终 PASS

### F-02：device1 固定 3 路软解回退（环境性，非芯片差异）

- 分类：环境性（历史被强杀测试进程泄漏低位 `channel_id`）
- 用例 / 范围：单芯 `--devices 1`，`channel_id` 从 0 起
- 期望 vs 实际：期望全硬解；实际恒定 3 路软解（如 24 路：21 硬解 + 3 软解）
- 复现命令：`python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode 0 --devices 1 --levels 24,32 --measure 5`
- 证据：证据 F·dev1（base0）对比 F·dev1（base100）
- 初步原因：被强杀进程遗留的 channel 0/1/2 未释放
- 影响与处理：不影响被测解码器；`--channel-base 100` 复测 0 回退。建议维护窗口重启/重置驱动清理

### F-03：高并发时源端 RTSP 会话上限（环境性）

- 分类：环境性（源端 NVR/摄像头并发会话上限）
- 用例 / 范围：超出源可提供的会话数继续加路
- 期望 vs 实际：期望继续增加；实际约：16 源混合 ~36–38、单局域网 NVR ~58、混合两 NVR ~77 后返回 `SETUP 500` / `InitRtspClientInstance failed`
- 复现命令：`python3 test/capacity_modes.py --urls-file <urls-file> --mode 0 --levels 48,72,79 --measure 5`
- 证据：证据 A（错误数随 level 上升）、证据 D/G
- 影响与处理：限制“最大路数”测量，非被测解码器回归；记为瓶颈，后续用本地高并发源复测

## 7. 跳过项

| 用例 / 范围 | 跳过原因 | 是否影响放行 | 处理 |
|---|---|---|---|
| C11 纯 NPU 上限（>77 路） | 缺本地高并发重推流（环境无 mediamtx/RTSP 服务），源端会话上限阻止继续上探 | 不影响本次“模式对比/芯片差异”结论；官方规格已核对 | 搭建本地源后补测 |
| C12 端到端延迟 / 高负载实时性 | 未接延迟测量；`target_fps=2` 仅证明出帧速率 | 不影响容量对比结论；影响“是否实时无积压”的判断 | 后续加延迟探针补测 |

## 8. 证据

- 脱敏结果摘录（入库）：`docs/test-evidence/capacity-fps2-results.txt`
- 原始日志：运行会话的临时目录 `cap_*.log`（含环境路径，未入库；可由 §5 命令复跑重新生成）
- 关键输出摘录：
  - 混合源 @79 三档：`mode=0/1/2 level=79 活跃=77 硬解=74 软解=3 ... 平均fps=2.25/2.19/3.23`
  - 干净 channel @79：`mode=0 level=79 活跃=79 硬解=79 软解=0 错误=0 ... dev0:hw27 dev1:hw26 dev2:hw26`
  - 单芯 dev0：`level=72 活跃=72 硬解=72 软解=0 ... 平均fps=2.23`
- 复跑方式：见 §5 命令表；结果应与本报告 §5“关键结果摘录”一致。

## 9. 未覆盖项

| 范围 | 未覆盖原因 | 影响 | 后续 |
|---|---|---|---|
| 纯 NPU 上限（>77 路，接近官方 128/芯） | 无本地高并发源 | 无法给出实测芯片上限，仅能以官方规格 + 单芯 72 路下限佐证 | 搭建本地重推流后补测 |
| 端到端延迟 / 积压 | 无延迟测量 | 高负载下“是否实时”未知 | 增加延迟探针 |
| 4K / H.264 / 不同 GOP 码流 | 本次源固定 1080p25 H.265、GOP≈1s | 结论不覆盖其他码流 | 按需扩展 |
| 泄漏通道清理后复测 | 需重启/重置驱动 | 当前用高位 channel 规避 | 维护窗口处理 |

## 10. 风险与后续

- 剩余风险：
  - 稀疏模式帧按 GOP 突发，最新帧新鲜度受 GOP 影响（tail 越小越旧）；本次未量化延迟。
  - 源端会话上限会掩盖真实 NPU 容量，生产扩容需以“源并发数”为约束评估。
  - 强制终止进程可能泄漏 VDEC channel（本次 F-02）；生产应优雅释放或使用递增高位 channel。
- 后续动作：
  - 搭建本地重推流，补测单芯/整机 NPU 上限（目标核对官方 128/芯）。
  - 增加端到端延迟探针，验证高负载下无积压。
  - 维护窗口重启清理 device1 泄漏通道后复测一次基线。

## 11. 结论

- 判定依据：§5 范围内 10 项用例全部 PASS；2 项 SKIP 已说明原因且不影响本次“三档模式容量对比 / 每芯片差异 / 官方规格核对”的结论；无未解决的范围内失败（F-01 已修复并复测通过；F-02/F-03 为环境性并已说明）。
- 是否可放行 / 合并 / 发布：**可合并/发布**（限于本报告范围；纯 NPU 上限与延迟仍待补测）。
- 需先解决的问题：无阻塞项。
