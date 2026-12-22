# 测试报告：昇腾解码容量 / 实时性 / 限速验证

- 报告日期：2026-12-22
- 结论：**PASS**（范围内必测项全部通过，无未解决的范围内失败；skip 与未覆盖项见 §7/§9）
- 被测版本：`ascend-ffmpeg` 分支；轮次 A 核心 `c2cfd30` / 稀疏限速 `8408e2f` / 脚本 `0d86cf9`，轮次 D `fceed6f`；轮次 B/C 为现场构建（具体提交未记录，见 §2）
- 报告人 / 执行人：项目开发（本地与现场实跑）
- 关联变更 / 任务：容量 / 实时性 / 出图间隔与 deadline pacing 验证
- 关联文档：`docs/OPTIMIZATION.md`、`docs/TROUBLESHOOTING.md`、`README.md`
- 脱敏说明：本报告不含真实 RTSP 地址、账号口令或私有 IP，相关处均以占位符表示。

## 1. 摘要

- 一句话结论：310P3 平台上，`target_fps=2` 时三档 `decode_mode` 并发上限一致（受源端 RTSP
  会话数约束）；`decode_mode=0` 时“能出帧”可到 64 路，但“实时不积压”上限约 **40 路**（48 临界）；
  46 路生产参数下解码健康；worker deadline pacing 将稳态出图间隔由 522.5ms 收敛到 **500.7ms**。
- 关键统计：
  - 轮次 A（三档模式容量）：10 组通过 / 0 组失败 / 2 组跳过（共 12 组；表中子项合计 42 项通过）；发现并修复缺陷 F-01。
  - 轮次 B（现场 `decode_mode=0` 容量/积压）：8 档全部开流且全硬解；实时上限约 40 路。
  - 轮次 C（46 路现场出图间隔）：46/46 路正常出图；44 路稳定（约 0.52~0.53s/帧）；单路异常见 F-05；
    每 ~63s 全局同步停顿见 F-04（外部业务侧 `npu-smi`，已修复）。
  - 轮次 D（deadline pacing）：稳态平均间隔 522.5 → 500.7ms（目标 500ms），>600ms 0 次。
- 阻塞/未覆盖摘要：无阻塞；纯 NPU 上限（>77 路）与 OSD 端到端延迟未测（见 §7、§9）。

## 2. 范围与版本

| 轮次 | 日期 | 被测对象 | 版本 / 提交 | 范围 |
|---|---|---|---|---|
| A | 2026-12-15 | `py_videodec.RtspDecoder` + `test/capacity_modes.py` | 分支 `ascend-ffmpeg`；核心 `c2cfd30`；稀疏限速 `8408e2f`；测试脚本 `0d86cf9`；FFmpeg-Ascend n4.4.1 | `target_fps=2`，`decode_mode=0/1/2`，3 个 device（310P3×3），真实 RTSP，阶梯“开一路保一路”，统计硬解/软解/出帧/每 device 分布 |
| B | 2026-12-18 | `py_videodec` + `test/probe_ascend_capacity.py capacity` | 现场构建（含诊断日志；具体提交未记录） | `target_fps=2`，`decode_mode=0`，devices 0/1，levels 8~64，`--warmup 5 --duration 30 --min-fps 1.8`，含积压判据 |
| C | 2026-12-21 | 业务进程 46 路（`decoderFps=2`、`inferenceFps=1`） | 现场业务进程（解码器构建同 B；具体提交未记录） | 出图间隔、业务丢帧、推理链路时延分析 |
| D | 2026-12-22 | `py_videodec` worker pacing | 分支 `ascend-ffmpeg`；`fceed6f` | 真实 RTSP 1080p25、`target_fps=2`，稳态出帧间隔 |

- 命名说明：轮次 A 执行时模块名为 `py_ascend_decoder.so`，后统一更名为 `py_videodec.so`
  （C++ 库 `libvideodec-c++.so`），行为一致。
- 不在范围（整体）：4K / H.264 / 不同 GOP 码流；长跑 soak；软解容量；纯 NPU 上限上探。

## 3. 环境

| 项 | 值 |
|---|---|
| OS / 架构 | Ubuntu 20.04.5 LTS，Linux 5.4.0-216，aarch64（Ascend 平台） |
| 运行时 / 依赖 | Python 3.8.10；numpy 1.24.4；CANN 8.3.RC1（8.3.0.1.200）；FFmpeg-Ascend n4.4.1（libavcodec 58.134.100）；npu-smi 25.3.rc1 |
| 配置 / 夹具 / 数据 | 轮次 A：`target_fps=2`，每 device 递增 `channel_id`；16 条真实 RTSP（脱敏）：H.265 1920×1080@25fps、GOP≈1s，混合集 = 5 局域网频道 + 11 公网频道。轮次 B：现场 46 路同类型源，devices 0/1。轮次 C：现场 46 路，`decoderFps=2`/`inferenceFps=1`。轮次 D：单路真实 RTSP 1920×1080@25fps |
| 外部服务 / 设备 | 3× Ascend 310P3：`device0/1` 位于 Atlas 300I Duo（2 芯/卡，约 44GB/芯）；`device2` 位于 Atlas 300V（单芯，约 21GB） |

## 4. 基线

| 轮次 | 基线 | 说明 |
|---|---|---|
| A | 无基线 | 此前无同口径容量数据；本次仅证明当前状态，不证明无回归 |
| B | 无基线 | 首次 `decode_mode=0` 现场积压口径测量 |
| C | 无同配置基线 | 现场业务日志分析，非 A/B 对照 |
| D | 改动前同源同环境实测 522.5ms（n=18 稳态） | 用于衡量 deadline pacing 的收益 |

## 5. 命令与结果

**轮次 A 统一前置**（执行目录：仓库根目录；需已 `bash build.sh py` 生成 `build/py_videodec.so`）：

```bash
export LD_LIBRARY_PATH="$PWD/temp/ffmpeg/build/ffmpeg-ascend/lib:<ASCEND_TOOLKIT>/lib64:<ASCEND_TOOLKIT>/runtime/lib64:${LD_LIBRARY_PATH:-}"
```

> `<urls-file>`、`<single-lan-url-file>`、`<mixed-urls-file>` 为脱敏后的源清单；
> `<single-lan-url-file>` 为同一局域网频道重复若干行，`<mixed-urls-file>` 为 5 局域网频道×12 +
> 11 公网频道×2。命令其余部分可直接复跑。执行时未记录每条命令耗时，需要时可复跑计时。

### 5.1 轮次 A：三档模式容量

| # | 命令 | 结果 | 统计（通过/失败/跳过） |
|---|---|---|---|
| C1 | `python3 test/capacity_modes.py --urls-file <urls-file> --mode 0 --target-fps 2 --devices 0,1,2 --levels 12,24,36,48 --settle 3 --measure 5` | PASS | 4/0/0 |
| C2 | `python3 test/capacity_modes.py --urls-file <urls-file> --mode 1 --target-fps 2 --devices 0,1,2 --levels 12,24,36,48 --settle 3 --measure 5` | PASS | 4/0/0 |
| C3 | `python3 test/capacity_modes.py --urls-file <urls-file> --mode 2 --target-fps 2 --devices 0,1,2 --levels 12,24,36,48 --settle 3 --measure 5` | PASS | 4/0/0 |
| C4 | `python3 test/capacity_modes.py --urls-file <single-lan-url-file> --mode 0 --target-fps 2 --devices 0,1,2 --levels 16,24,32,48,60,72 --settle 3 --measure 5` | PASS | 6/0/0 |
| C5 | `python3 test/capacity_modes.py --urls-file <single-lan-url-file> --mode 2 --target-fps 2 --devices 0,1,2 --levels 48,60,72 --settle 3 --measure 6` | PASS | 3/0/0 |
| C6 | `python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode {0,1,2} --target-fps 2 --devices 0,1,2 --levels 79 --settle 3 --measure 6` | PASS | 3/0/0 |
| C7 | `python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode 0 --target-fps 2 --devices 0,1,2 --channel-base 100 --levels 79 --settle 3 --measure 6` | PASS | 1/0/0 |
| C8 | (1) `python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode 0 --target-fps 2 --devices 0 --levels 24,28,32,36 --settle 3 --measure 5`；(2) `python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode 0 --target-fps 2 --devices 0 --levels 40,48 --settle 3 --measure 5`；(3) `python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode 0 --target-fps 2 --devices 0 --channel-base 100 --levels 56,64,72 --settle 3 --measure 5` | PASS | 9/0/0 |
| C9 | (1) `python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode 0 --target-fps 2 --devices 1 --levels 24,32 --settle 3 --measure 5`；(2) `python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode 0 --target-fps 2 --devices 1 --channel-base 100 --levels 24,32 --settle 3 --measure 5`；(3) `python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode 0 --target-fps 2 --devices 2 --levels 24,28,32,36 --settle 3 --measure 5` | PASS | 6/0/0 |
| C10 | 稀疏限速修复复测：原命令为手工 py 调用（未留存）；等价复跑：`python3 test/capacity_modes.py --urls-file <urls-file> --mode 2 --target-fps 2 --devices 0,1,2 --levels 12 --settle 3 --measure 5` | PASS | 2/0/0 |
| C11 | 纯 NPU 上限（>77 路）上探 | SKIP | 0/0/1 |
| C12 | 端到端 OSD 延迟 / 高负载实时性 | SKIP | 0/0/1 |

> 统计口径：C9 统计列计首次测量 6 项（dev1 的 2 项 + dev2 的 4 项），dev1 的 `--channel-base 100` 2 项为 F-02 复测，不计入统计列。

关键结果：

- 16 条真实源三档（levels 12→48）：mode0/1 在 36 路起源端报 `SETUP 500`，活跃约 31→36；
  mode2 同口径活跃约 33→38，平均出帧 2.7–2.85fps（限速修复后）。
- 混合源 @79 路三档：均 **77 活跃 / 74 硬解 / 3 软解回退**，稳定 77；平均出帧
  mode0=2.25、mode1=2.19、mode2=3.23fps。
- 干净 channel（`--channel-base 100`）@79 路：**79 活跃 / 79 硬解 / 0 回退**
  （dev0 27、dev1 26、dev2 26）。
- 单芯片 dev0：24→72 路全部硬解、0 回退（受源端会话上限，未触芯片上限）。
- 单芯片 dev1（channel 0 起）：恒定少 3 路硬解；`--channel-base 100` 后 24/32 路全硬解
  → 泄漏而非芯片差异（见 F-02）。

### 5.2 轮次 B：现场 `decode_mode=0` 容量与积压

执行目录：仓库根目录；`<urls-file>` 为现场 46 路源清单（脱敏）。执行命令：

```bash
python3 test/probe_ascend_capacity.py capacity \
  --urls <urls-file> --devices 0,1 \
  --channels 8,16,24,32,40,48,56,64 \
  --target-fps 2 --decode-mode 0 --sparse-tail -1 \
  --warmup 5 --duration 30 --min-fps 1.8 \
  --json /tmp/cap_fps2_decode0.json
```

结果（同时采集 `ASCEND_DEC_LOG=frames` 与 `npu-smi` VDEC 利用率）：

| 路数 | 开流/硬解 | pkt/decoded fps | decoded_media_rate | pkt_drift 中位 | CPU | VDEC |
|---|---|---|---|---|---|---|
| 8~40 | N/N 全硬解 | 25/25 | 1.000 | ~0 | 95→424% | 1→6% |
| 48 | 48/48 | 23.9 | 0.960 | 1060ms | 666% | 8/7% |
| 56 | 56/56 | 19.0 | 0.785 | 8163ms | 717% | 7/6% |
| 64 | 64/64 | 16.8 | 0.670 | 7951ms | 765% | 7/6% |

- 判定：`demux_wait` p95 由 60ms 降到 0.2ms（socket 积压）、`pkt_fps` 与 `decoded_fps` 同步下降、
  `decoded_media_rate < 1`、`pkt_drift` 持续增长、VDEC 利用率仅 6~8%
  → 瓶颈在主机 CPU / D2H / 全解接收路径，不是 VDEC 或源端。
- 结论：**能出帧上限 64 路；“实时不积压”上限约 40 路（48 临界）**。
- 观察：每实例 `release` 约 3s（64 路档 teardown ~200s）；每级释放后 RSS 基线递增
  （1.06→4.04GB）。

### 5.3 轮次 C：46 路现场出图间隔与卡顿归因

分析对象：现场业务日志（46 路，`decoderFps=2`、`inferenceFps=1`，约 10.5 分钟）；
未写入私有地址/凭据。

结果：

- 46/46 路开流成功、0 失败；稳态合计出图约 86~94fps（目标 92fps）。
- 44 路平均间隔约 0.52~0.53s、超 2s 为 0、最大 1.1~1.9s。
- 相机 593：平均 0.676s、超 2s 共 23 次、最大 10.03s；相机 609 在末尾出现 9.70s
  （均见 F-05，单路源流问题）。
- 约每 63s 出现一次 1.0~1.7s 的**全路同秒**尖峰（多路最大间隔同秒，如 15 路/12 路），
  与 MQTT `type=1` 设备遥测每 60s 同步 `npu-smi info` 对齐（见 F-04，外部已修复）。
- 业务侧 `丢帧` 计数经确认来自 `frame_timeout = 1/target_fps + 2.0 ≈ 3s` 的陈旧帧丢弃，
  不等于解码丢包（`docs/TROUBLESHOOTING.md` 4.8）。
- 判定：**PASS**（解码侧 46 路健康）；F-04/F-05 为环境性/单流问题记录，不影响本端判定。

### 5.4 轮次 D：deadline pacing 验证

前置：`bash build.sh py`；运行 `LD_LIBRARY_PATH` 含 `build/`、ffmpeg-ascend/lib 与昇腾运行库。
测量方式：单路真实 RTSP（1920×1080@25fps），`RtspDecoder(url, 0, 5, target_fps=2, ...)`，
连续调用 `decode_frame()` 40 次，记录相邻返回时刻差（剔除首帧后的稳态区间 n=38）。

结果：

| 项 | 改动前（n=18 稳态） | 改动后（n=38 稳态） |
|---|---|---|
| 平均间隔 | 522.5ms | **500.7ms** |
| 中位 | 520.2ms | 502.9ms |
| 标准差 | 14.9ms | 29.4ms |
| 最小 / 最大 | 502.5 / 568.8ms | 420.8 / 568.0ms |
| >600ms 次数 | 0 | **0** |

- 判定：PASS。平均间隔收敛到目标 500ms；无 >600ms 事件。

## 6. 失败与异常

> 说明：以下为测试/现场观察到的缺陷与环境异常；**无未解决的范围内失败**。

### F-01：稀疏模式出帧率低于 target_fps（预存缺陷，已修复）

- 分类：预存（新特性缺陷）
- 范围：`decode_mode=2`、`target_fps=2`、GOP≈1s 的真实流
- 期望 vs 实际：期望 ≥2fps；实际约 1fps
- 复现：`python3 test/capacity_modes.py --urls-file <urls-file> --mode 2 --target-fps 2 --devices 0,1,2 --levels 12 --settle 3 --measure 5`
- 初步原因：稀疏帧按 GOP 突发到达，叠加 worker 固定最小间隔限速，砍掉同一突发第 2/3 帧
- 处理与复测：稀疏模式关闭 worker 限速；复测出帧 2.7–2.85fps，≥ target → PASS

### F-02：device1 恒定 3 路软解回退（环境性，非芯片差异）

- 分类：环境性（被强杀测试进程泄漏低位 `channel_id`）
- 范围：单芯 `--devices 1`，`channel_id` 从 0 起
- 期望 vs 实际：期望全硬解；实际恒定 3 路软解（如 24 路：21 硬解 + 3 软解）
- 复现：`python3 test/capacity_modes.py --urls-file <mixed-urls-file> --mode 0 --devices 1 --levels 24,32 --measure 5`
- 处理与复测：`--channel-base 100` 后 24/32 路全硬解、0 回退；建议维护窗口重启/重置驱动清理

### F-03：高并发时源端 RTSP 会话上限（环境性）

- 分类：环境性（源端 NVR/摄像头并发会话上限）
- 范围：超出源可提供的会话数继续加路
- 期望 vs 实际：约 16 源混合 ~36–38、单局域网 NVR ~58、两 NVR 混合 ~77 后返回
  `SETUP 500` / `InitRtspClientInstance failed`
- 复现：`python3 test/capacity_modes.py --urls-file <urls-file> --mode 0 --levels 48,72,79 --measure 5`
- 处理：限制最大路数测量的因素，非被测解码器回归；后续用本地高并发源复测

### F-04：每 ~63s 全路同步停顿 1.0~1.7s（环境性，外部业务侧，已修复）

- 分类：环境性（业务进程同步 `npu-smi info` 采集）
- 范围：46 路 `decoderFps=2` 现场
- 现象：多路最大间隔落在同一秒（15 路 @11:13:46、12 路 @11:15:52、9 路 @11:21:08），
  停顿在 MQTT `type=1` 遥测发布前 1~3s 出现；60s 定时 + ~3s `npu-smi` 执行 ≈ 63s 周期
- 处理：业务仓（`nofar-ai-box`）将 `npu-smi` 采集改后台缓存；本仓库无需改动
- 复现方式：临时调大遥测 `interval`（如 300s）观察同秒越限预警周期随之拉长

### F-05：单路（相机 593）持续大间隔（环境性，单流源端）

- 分类：环境性（该路源流/链路问题）
- 现象：593 平均间隔 0.676s、超 2s 共 23 次、最大 10.03s；其余 44~45 路稳定；
  609 末尾一次 9.70s。异常不呈“多路同秒”，排除全局资源
- 处理：现场单独排查该相机/NVR 会话；必要时该路加 `ASCEND_DEC_LOG=frames` 看
  `demux_wait_ms`/`pkt_iat_ms`/`conv_ms`

## 7. 跳过项

| 用例 / 范围 | 跳过原因 | 是否影响放行 | 处理 |
|---|---|---|---|
| C11 纯 NPU 上限（>77 路） | 缺本地高并发重推流（环境无 mediamtx/RTSP 服务），源端会话上限阻止继续上探 | 不影响“模式对比/芯片差异”结论；官方规格已核对 | 搭建本地源后补测 |
| C12 端到端 OSD 延迟（摄像头编码→保存） | 未接 OSD 延迟测量；`target_fps=2` 仅证明出帧速率；轮次 B 只测了积压指标 | 不影响容量对比结论；影响端到端绝对延迟评估 | 用 `probe_ascend_capacity.py latency` 补测 |

## 8. 证据

- 原始日志：轮次 A 的 `cap_*.log`、轮次 B 的 `logs/cap_fps2_decode0.log` 与
  `logs/dec_cap_fps2_decode0_frames.jsonl`（均为本地临时/忽略目录，未入库；可按 §5 命令复跑）。
- 关键输出摘录（脱敏）：
  - 混合源 @79 三档：`mode=0/1/2 level=79 活跃=77 硬解=74 软解=3 ... 平均fps=2.25/2.19/3.23`
  - 干净 channel @79：`mode=0 level=79 活跃=79 硬解=79 软解=0 错误=0 ... dev0:hw27 dev1:hw26 dev2:hw26`
  - 单芯 dev0：`level=72 活跃=72 硬解=72 软解=0 ... 平均fps=2.23`
  - 轮次 B：见 §5.2 表（64 路 `decoded_media_rate=0.670`、`pkt_drift` 中位 7951ms）
  - 轮次 D：见 §5.4 表（522.5 → 500.7ms）
- 复跑方式：按 §5 命令执行，结果应与对应表格一致。

## 9. 未覆盖项

| 范围 | 未覆盖原因 | 影响 | 后续 |
|---|---|---|---|
| 纯 NPU 上限（>77 路，官方 128 路/芯） | 无本地高并发源 | 无法给出实测芯片上限，仅以官方规格 + 单芯 72 路下限佐证 | 搭建本地重推流后补测 |
| 端到端 OSD 延迟 | 未接 OCR 测量 | 只能给出出图间隔/积压，不能给出摄像头→应用绝对延迟 | 用 `latency` 子命令补测 |
| 4K / H.264 / 不同 GOP 码流 | 源固定 1080p25 H.265、GOP≈1s | 结论不覆盖其他码流 | 按需扩展 |
| 长跑 soak | 未做 2h 以上长稳 | RSS/句柄长稳仅短时验证 | 盒子上跑 2h soak |
| 泄漏通道清理后复测 | 需重启/重置驱动 | 当前用高位 channel 规避 | 维护窗口处理 |

## 10. 风险与后续

- 剩余风险：
  - 稀疏模式按 GOP 突发，最新帧新鲜度受 GOP 影响（tail 越小越旧）；本轮未量化端到端延迟。
  - 源端会话上限会掩盖真实 NPU 容量，扩容需以“源并发数”为约束评估。
  - 强制终止进程可能泄漏 VDEC channel（F-02）；生产应优雅释放或使用高位 `channel_id`。
  - `decode_mode=0` 高路数（≥48）受主机 CPU/D2H 限制；生产 >40 路需降 fps、稀疏或拆进程。
  - 单路源流异常（F-05）需现场侧排查。
- 后续动作：
  - 搭建本地高并发重推流，补测单芯/整机 NPU 上限。
  - 用 `test/probe_ascend_capacity.py latency` 补端到端延迟测量。
  - 维护窗口清理泄漏通道后复测基线。
  - 对现场异常单路（593）单独取诊断日志归因。

## 11. 结论

- 判定依据：轮次 A 的 10 组范围内用例全部 PASS，2 组 SKIP 已说明原因且不影响本次
  “三档模式容量对比 / 每芯片差异”的结论；轮次 B/C/D 的验证与观察结果符合预期，
  无未解决的范围内失败（F-01 已修复并复测通过；F-02~F-05 为环境性并已说明）。
- 是否可放行 / 合并 / 发布：**可合并/发布**（限于本报告范围；纯 NPU 上限与
  端到端延迟仍待补测）。
- 需先解决的问题：无阻塞项。
