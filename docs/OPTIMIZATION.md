# 优化建议与基线记录

本文件登记 `nvidia-ffmpeg` 分支基于现状证据、可追溯、可独立验收的优化项与后续规划；
不在此文件中直接执行重构。结构说明见 [`ARCHITECTURE.md`](ARCHITECTURE.md)「项目结构与职责」，
本机测试证据见 [`TEST_REPORT.md`](TEST_REPORT.md)。

## 现状快照

- 最后更新：2026-12-22
- 分析范围：`nvidia-ffmpeg` 分支全量（`include/`、`src/`、`test/`、`skills/`、`docs/`、
  `ffmpeg/`、`build.sh`、`CMakeLists.txt`）
- 结构说明：[`docs/ARCHITECTURE.md`](ARCHITECTURE.md)「项目结构与职责」
- 基线命令与结果（执行目录：仓库根；本机 Ubuntu 24.04 / RTX 3050 / 系统 FFmpeg 6.1.1）：
  - `NVIDIA_FFMPEG_PREFIX=<ffmpeg-prefix> bash build.sh cli`：通过（产物 `build/nvidia_decoder`、
    `build/libvideodec-c++.so`）
  - `NVIDIA_FFMPEG_PREFIX=<ffmpeg-prefix> bash build.sh py`：通过（产物 `build/py_videodec.so`）
  - `bash -n build.sh ffmpeg/ffmpeg_build.nvidia.sh`：通过
  - `python3 -m py_compile test/*.py skills/decoder-log-analysis/scripts/*.py`：通过
  - `python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py`：2 tests OK
  - `python3 test/probe_nvidia_capacity.py info --urls temp/rtsp_urls`：16/16 流可达
  - 单路/容量/并发/60s 压测结果：见 `TEST_REPORT.md` §5–§6（16 路真实 HEVC 1080p25 全硬解；
    16 路 60s+重建 0 错误；24 路复用 URL 23/24 开流、23/23 硬解）
  - `git diff --check`：通过
- 已知约束与风险：
  - 无 CI；容量/容量尾值受源端公网流波动影响（同源对比，非隔离网络）。
  - 运行时必须加载带 cuvid 的 FFmpeg-NVIDIA；否则 `Auto` 退软解。
  - `ffmpeg/ffmpeg_build.nvidia.sh` 目标 FFmpeg 6.0，本次本机验证用系统 FFmpeg 6.1.1，
    自编脚本完整编译流程未实测（见 OPT-008）。
  - 多路内存约 260 MB/路（1080p HEVC + NVDEC/CUDA 运行时）；未测 >24 路、多 GPU 与 2h soak。

## 待优化项

### OPT-001 增加本地样本自动化冒烟测试

- 状态：`proposed`
- 优先级：P1
- 类别：测试与验证
- 证据：本机冒烟与容量验证目前均为手工命令（`TEST_REPORT.md` §5）；`test/` 下脚本需要
  RTSP 或手工准备样本，缺少可在 CI/提交前运行的本地文件自动化用例。
- 问题与影响：回归需要人工执行且依赖本地 mp4，缺陷不易在提交前发现。
- 建议：新增 `test/test_decoder_smoke.py`，用 `SAMPLE_MP4` 环境变量指定样本，调用
  `build/nvidia_decoder` 断言解码/保存帧数与 `ffprobe -count_frames` 一致，覆盖
  `--hw`/`--sw`/`--keyframe-only`；未提供样本时 `pytest.skip()` 并说明原因。
- 验收标准与验证命令：`SAMPLE_MP4=/path/sample.mp4 python3 -m pytest test/test_decoder_smoke.py -q`
  通过；未设环境变量时输出 skip 且退出码 0。
- 风险与回滚：仅新增测试文件，可删除回滚。
- 涉及路径：`test/test_decoder_smoke.py`（新增）
- 发现日期：2026-12-22

### OPT-002 补充 CUVID 帧类型（pict_type）诊断

- 状态：`proposed`
- 优先级：P2
- 类别：诊断/可观测性
- 证据：实测 `h264_cuvid`/`hevc_cuvid` 输出帧 `pict_type` 为 `AV_PICTURE_TYPE_NONE`，
  `NVIDIA_DEC_LOG` 的 `type` 字段显示 `?`（`TEST_REPORT.md` §5.2 备注）。
- 问题与影响：逐帧日志无法按 I/P/B 过滤与统计帧型，只能依赖关键包近似关键帧。
- 建议：在核心“关键包后首帧”标志外，结合 `AVFrame.key_frame`（若可用）或码流 NALU
  解析补充帧类型，仅用于诊断日志与 `only_key_frame` 参考，不改变解码路径。
- 验收标准与验证命令：`NVIDIA_DEC_LOG=frames` 对本地 H.264/HEVC 样本输出 I 帧 `type=I`，
  非关键帧不再全为 `?`；关键帧计数与 `sparse_dropped` 统计一致。
- 风险与回滚：需多码流实测验证，避免误标影响 `only_key_frame`；可仅改日志字段并单笔回滚。
- 涉及路径：`src/decoder.cpp`、`src/log.cpp`、`include/log.hpp`
- 发现日期：2026-12-22

### OPT-003 长跑 soak、多 GPU 与 OSD 端到端补测

- 状态：`proposed`
- 优先级：P1
- 类别：测试与验证
- 证据：现有本机报告仅覆盖单 RTX 3050、16 路真实流/24 路复用 URL、60s 压测与本地首帧
  耗时（`TEST_REPORT.md` §5.4、§9）；无 2h 长跑、多 GPU 分配、无 cv2/OCR 的 OSD 实测。
- 问题与影响：长期内存趋势、跨 GPU 选择与摄像头端到端延迟尚未验证，发布前风险未知。
- 建议：在目标机补跑：
  - `python3 test/stress_decode.py --urls-file temp/rtsp_urls --streams 16 --runtime 7200 --inject-every 30 --decoder auto --device-id 0`
  - `python3 test/probe_nvidia_capacity.py capacity --urls temp/rtsp_urls --channels 24,32 --devices 0,1 --duration 20 --target-fps 2 --decode-mode 0`
  - 安装 cv2+OCR 后用 `python3 test/probe_nvidia_capacity.py latency --url <单路RTSP> --saves 20`
- 验收标准与验证命令：2h 压测 0 非环境性错误且 RSS/句柄无持续增长趋势；多卡输出每路
  `device_id` 与 nvidia-smi 一致；OSD 延迟样本写入 `TEST_REPORT.md`。
- 风险与回滚：占用 GPU、源端会话与长时间窗口；仅运行测试不改代码，无回滚风险。
- 涉及路径：`docs/TEST_REPORT.md`、`test/stress_decode.py`、`test/probe_nvidia_capacity.py`
- 发现日期：2026-12-22

### OPT-004 统一构建/运行环境脚本

- 状态：`proposed`
- 优先级：P2
- 类别：入口与脚本
- 证据：`NVIDIA_FFMPEG_PREFIX`、`LD_LIBRARY_PATH`、`PYTHONPATH` 在 `README.md`、
  `docs/USAGE.md`、`docs/TROUBLESHOOTING.md`、`docs/TEST_REPORT.md` 多处重复。
- 问题与影响：环境漏配会导致误退软解或 `import py_videodec` 失败，重复命令易漂移。
- 建议：新增 `scripts/env.sh`，按 `NVIDIA_FFMPEG_PREFIX` / `/app/ffmpeg-nvidia` /
  `temp/ffmpeg/build/ffmpeg-nvidia` 探测并导出环境变量；文档引用该脚本。
- 验收标准与验证命令：`source scripts/env.sh && ldd build/py_videodec.so | grep -c 'not found'`
  输出 0；`docs/` 与 `README.md` 完整命令只保留一处或均指向脚本。
- 风险与回滚：纯新增脚本，不影响构建/运行；可删除回滚。
- 涉及路径：`scripts/env.sh`（新增）、`docs/USAGE.md`、`docs/TROUBLESHOOTING.md`
- 发现日期：2026-12-22

### OPT-005 多卡调度与显存/会话资源保护

- 状态：`proposed`
- 优先级：P2
- 类别：性能/可靠性
- 证据：`device_id` 仅透传 cuvid `gpu` 选项（`src/decoder.cpp`）；多卡轮询由调用方
  `test/decoder_utils.open_many(device_id=[0,1])` 完成；高并发时无显存/会话上限预检或告警。
- 问题与影响：单卡超额时可能打开失败或回退软解，调用方缺少自动调度与明确的资源告警。
- 建议：打开硬解前可选查询显存/会话状态，或根据连续失败自动调度到其他 GPU；失败回退
  日志输出 GPU index 与错误码。默认保持现有行为。
- 验收标准与验证命令：多卡环境模拟单卡高占用时可按配置切换 GPU 或输出明确告警；
  单卡路径 `probe_hw_concurrency` 行为不变。
- 风险与回滚：涉及驱动查询，需多卡验证；保留开关默认关闭，必要时 revert 该提交。
- 涉及路径：`src/decoder.cpp`、`include/decoder.h`、`test/probe_hw_concurrency.py`
- 发现日期：2026-12-22

### OPT-006 保留最近一次解码器元数据（API 生命周期）

- 状态：`proposed`
- 优先级：P2
- 类别：接口/文档同步
- 证据：`used_hw()`/`decoder_name()` 在 EOF/释放 `close_stream()` 后复位为 false/none
  （`TEST_REPORT.md` §5.2 备注）；脚本/调用方若在结束后读取会得到误判。
- 问题与影响：API 语义易被误用；当前仅靠文档提示在解码期间读取。
- 建议：可选在 `close_stream()` 保留最近一次 decoder 名称与 used_hw 供诊断/统计读取，
  或增加显式“最后一次元数据”接口；同步更新 `docs/USAGE.md` 与测试。
- 验收标准与验证命令：本地样本解码 EOF 后 `used_hw()` 仍能反映刚结束的解码器（若选择该
  方案）且现有 `probe`/`bench` 脚本行为一致；`python3 -m py_compile test/*.py` 通过。
- 风险与回滚：改元数据生命周期需回归所有 `used_hw` 读取点；可回退该次改动。
- 涉及路径：`src/decoder.cpp`、`src/py_nvidia_decoder_bind.cpp`、`docs/USAGE.md`
- 发现日期：2026-12-22

### OPT-007 容量脚本设备利用率改为周期采样

- 状态：`proposed`
- 优先级：P2
- 类别：测试与验证
- 证据：`test/probe_nvidia_capacity.py` 的 `nvidia_gpu_usage()` 仅在每级结束时采样一次；
  稀疏模式按 GOP 突发导致 NVDEC 瞬时值在 0%~24% 波动（`TEST_REPORT.md` §5.4 C2 脚注）。
- 问题与影响：单点采样可能低估/高估 GPU 负载，不利于跨模式对比。
- 建议：在每级测量窗口内每秒采样一次，汇总 avg/max/p95 写入 JSON 与打印行；保留
  `--no-npu`/`--no-gpu` 开关。
- 验收标准与验证命令：`python3 test/probe_nvidia_capacity.py capacity --urls temp/rtsp_urls --channels 4 --duration 10 --decode-mode 2 --json /tmp/cap.json`
  输出包含 GPU/NVDEC 的 avg 与 max；字段与旧 JSON 向后兼容。
- 风险与回滚：仅测试脚本改动，不影响库/CLI；单文件可回滚。
- 涉及路径：`test/probe_nvidia_capacity.py`
- 发现日期：2026-12-22

### OPT-008 实测 FFmpeg-NVIDIA 构建脚本完整流程

- 状态：`proposed`
- 优先级：P1
- 类别：构建与文档同步
- 证据：本机验证使用系统 FFmpeg 6.1.1（含 cuvid）；`ffmpeg/ffmpeg_build.nvidia.sh` 目标
  FFmpeg 6.0，脚本本次仅做语法检查（`bash -n`），未完整编译/冒烟（`TEST_REPORT.md` §9）。
- 问题与影响：脚本中的 nv-codec-headers tag、configure 参数与冒烟路径未经端到端实证，
  部署到新机器可能在 configure/编译阶段失败。
- 建议：在干净 x86_64 + NVIDIA 驱动环境运行
  `bash ffmpeg/ffmpeg_build.nvidia.sh --sample sample.h264`，记录耗时与产物；
  如脚本失败，修正后更新 `docs/USAGE.md` 的 tag/参数说明。
- 验收标准与验证命令：脚本末尾打印 `h264_cuvid / hevc_cuvid / cuda` 检查与硬解冒烟通过；
  `build.sh py` 能使用该前缀构建并 `import py_videodec` 实测 `used_hw()=true`。
- 风险与回滚：构建耗时与磁盘占用（`temp/` 已忽略）；脚本失败仅影响构建流程，可回退脚本。
- 涉及路径：`ffmpeg/ffmpeg_build.nvidia.sh`、`docs/USAGE.md`
- 发现日期：2026-12-22

## 已完成 / 已否决

| 编号 | 结果 | 证据或原因 | 日期 |
|---|---|---|---|
| OPT-101 | done | 移植/实现 NVIDIA NVDEC 硬解后端：CUVID 解码器映射、`device_id`→`gpu`、pkt_timebase、FFmpeg 6.x RTSP timeout、软解回退、稀疏解码、诊断日志；`bash build.sh cli/py` 通过 | 2026-12-22 |
| OPT-102 | done | 修复多路并发 numpy 懒导入死锁：`src/py_nvidia_decoder_bind.cpp` 模块初始化预加载 numpy；4/8/12/16/24 路容量测试与 16 路压测稳定执行（`TEST_REPORT.md` §5.4、§6） | 2026-12-22 |
| OPT-103 | done | 修复 `test/probe_nvidia_capacity.py`：FFmpeg 6.x `-stimeout`→`-timeout`；latency 元数据在 release 前保存；无 cv2 可跳过存图/OCR | 2026-12-22 |
| OPT-104 | done | 新增 `test/bench_single_decode.py` 单路硬/软解/限速/稀疏基准并用于报告 §5 | 2026-12-22 |
| OPT-105 | done | 完成本机真实流容量/并发/60s 压测与优化对比报告：`docs/TEST_REPORT.md`（16 路全硬解、24 路复用 23/24 开流） | 2026-12-22 |
| OPT-106 | done | 按项目结构说明/测试报告/优化建议规范整理文档：补 `docs/ARCHITECTURE.md` 结构与职责、`docs/TEST_REPORT.md` 11 节结构、`docs/OPTIMIZATION.md` 基线与验收字段 | 2026-12-22 |


## 待确认问题

- `decode_mode=2`（稀疏模式）是否作为生产低频取帧默认值：当前保持默认全解，生产由调用方
  指定 `decode_mode`/`target_fps`；需业务侧确认对首帧 GOP 等待与帧突发延迟的容忍度。

## 变更记录

| 日期 | 变更 | 验证 |
|---|---|---|
| 2026-12-22 | 初始分析：NVIDIA 硬解移植、numpy 死锁/脚本修复、本机真实流测试与文档归档 | `bash build.sh cli/py`、`python3 -m py_compile ...`、skill 自测 2 passed、`git diff --check` |
| 2026-12-22 | 按 project-structure / test-report 规范整理 `ARCHITECTURE.md`、`TEST_REPORT.md`、`OPTIMIZATION.md` | 文档结构与命令表核对；`git diff --check` |
