# 架构与实现说明

本文档描述工作原理、项目结构与解码实现细节；使用与构建见 [USAGE.md](USAGE.md)，
故障排查见 [TROUBLESHOOTING.md](TROUBLESHOOTING.md)，诊断日志见 [DIAGNOSTICS.md](DIAGNOSTICS.md)。

## 工作原理

- 低延迟拉流：RTSP 解复用开启 `AVFMT_FLAG_NOBUFFER`，解码器开启 `AV_CODEC_FLAG_LOW_DELAY`。
- 硬件解码：使用 FFmpeg CUVID 解码器（`h264_cuvid` / `hevc_cuvid` 等），底层
  **NVIDIA NVDEC**；通过 `avcodec_find_decoder_by_name()` 按编码类型选择，不可用或打开
  失败时按 `Auto` 回退软解；`Hw` 强制硬解。多 GPU 通过 cuvid 的 `gpu` 选项指定
  （`VideoDecoder::set_device_id()` / `RtspDecoder(device_id=...)`）。
- `AVCodecContext.pkt_timebase` 取自输入流时基，避免 cuvid 时间戳换算告警。

1. 打开输入并探测流信息，找到视频流
2. 按编码类型选择解码器：优先 CUVID 硬解，否则回退软解（`--hw` 可强制）
3. 创建 FFmpeg 内置 MJPEG 编码器，配置 `swscale` 完成解码格式 → JPEG 格式转换
4. 主循环：读帧（内部读包 → NVDEC 硬解）→ 按保存间隔截帧 → 转码 JPEG → 按保存时间命名写文件
5. RTSP 断线自动重连（默认最多 3 次）
6. `Ctrl+C` 安全退出并打印统计

## 项目结构与职责

> 本文档同时作为项目结构说明（项目约定，不另建 STRUCTURE.md）。
> 最后更新：2026-12-22 · 最近核对命令：`bash -n build.sh && bash -n ffmpeg/ffmpeg_build.nvidia.sh && python3 -m py_compile test/*.py skills/decoder-log-analysis/scripts/*.py`

### 项目职责与入口

- **一句话职责**：在 x86_64 + NVIDIA RTX 平台上，通过 NVDEC/CUVID 或软解解码本地视频/RTSP
  流，提供 CLI、C++ 共享库、Python 模块三种取帧产物，并附带诊断日志与测试探针。
- **程序入口**：
  - CLI：`build/nvidia_decoder`（由 `src/nvidia_decoder.cpp` 编译）
  - C++ 库：`build/libvideodec-c++.so`（公共头 `include/decoder.h`）
  - Python：`build/py_videodec.so`（`import py_videodec`，类 `RtspDecoder`）
- **构建/验证入口**：
  - 构建：`bash build.sh [cli|lib|py|all]` / `CMakeLists.txt`
  - FFmpeg 准备：`bash ffmpeg/ffmpeg_build.nvidia.sh`
  - 静态与脚本检查：`python3 -m py_compile test/*.py skills/decoder-log-analysis/scripts/*.py`；
    `python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py`
- **分层**：
  - 解码核心：`include/decoder.h` + `src/decoder.cpp`（输入打开、解码器选择、读帧、像素转换、重连）
  - 诊断基础设施：`include/log.hpp` + `src/log.cpp`（`NVIDIA_DEC_LOG` JSONL）
  - 出口适配：`src/nvidia_decoder.cpp`（CLI + JPEG）、`src/py_nvidia_decoder_bind.cpp`（pybind11 + 最新帧槽）
  - 验证与工具：`test/`（压测/探针/基准）、`skills/decoder-log-analysis/`（日志分析 skill）
  - 文档：`docs/`（用法、架构/结构、诊断、排障、测试报告、优化建议）

```text
ffmpeg_decoder/（nvidia-ffmpeg 分支）
├── include/
│   ├── decoder.h                   # 共享解码核心 API（lib 公共头，外部 C++ include）
│   ├── log.hpp                     # 诊断日志接口（NVIDIA_DEC_LOG）
│   └── py_nvidia_decoder_bind.hpp  # pybind11 模块 RtspDecoder 类声明（内部）
├── src/
│   ├── decoder.cpp                 # 共享解码核心实现（输入/解码器选择/帧读取/转换/重连）
│   ├── log.cpp                     # 诊断日志实现（JSONL 汇总/逐帧/CPU 采样）
│   ├── nvidia_decoder.cpp          # CLI 主程序（参数解析 + JPEG 存图）
│   └── py_nvidia_decoder_bind.cpp  # pybind11 模块实现 + 模块注册
├── CMakeLists.txt                  # CMake 构建配置（含 libvideodec-c++.so 共享库）
├── build.sh                        # 一键构建脚本（cli / lib / py / all）
├── docs/
│   ├── USAGE.md                    # 使用与构建指南（CLI / API / 部署 / 测试脚本）
│   ├── ARCHITECTURE.md             # 架构、实现与项目结构说明（本文件）
│   ├── DIAGNOSTICS.md              # 诊断日志字段、判读与离线分析
│   ├── TROUBLESHOOTING.md          # 故障排查（症状 / 原因 / 处理 / 验证）
│   ├── TEST_REPORT.md              # 本机测试报告（冒烟 / 单路优化 / 并发容量）
│   └── OPTIMIZATION.md             # 优化建议、基线快照与后续规划
├── ffmpeg/
│   └── ffmpeg_build.nvidia.sh      # 带 nvdec/cuvid 的 FFmpeg 6.0 编译脚本
├── skills/
│   └── decoder-log-analysis/       # 诊断日志分析 skill（流程 + 字段口径 + 报告脚本 + 自测）
├── test/                           # 测试 / 压测脚本
│   ├── stress_decode.py            #   多路压测 + 断流注入 + RSS 观测
│   ├── repro_py_videodec_nvidia.py #   现场复现 / 出帧验证（直连或现申请 RTSP）
│   ├── probe_hw_concurrency.py     #   NVDEC 并发/常驻容量探针
│   ├── probe_nvidia_capacity.py    #   容量/延迟/内存探针（info/latency/capacity/latency-frames）
│   ├── bench_single_decode.py      #   单路硬/软解/限速/稀疏基准（JSON 输出）
│   ├── decoder_utils.py            #   批量开流 open_many（多 GPU 轮询）
│   └── capacity_modes.py           #   fps 定值下三档 decode_mode 容量测试
├── build/                          # 构建目录（不纳入版本管理）
│   ├── cpp/                        #   cli / lib 的 CMake 构建树
│   ├── py/                         #   py 模块的 CMake 构建树
│   ├── nvidia_decoder              #   CLI 可执行文件
│   ├── libvideodec-c++.so          #   共享解码核心（C++ 链接）
│   └── py_videodec.so              #   pybind11 模块（import py_videodec）
├── temp/                           # 本地 FFmpeg 源码/产物与测试临时文件（不纳入版本管理）
└── README.md
```

### 目录职责

| 路径 | 职责 | 边界 / 备注 |
|---|---|---|
| `include/` | 对外 API 与内部 pybind 声明 | `decoder.h` 为公共头；`py_nvidia_decoder_bind.hpp` 仅 py 目标包含 |
| `src/` | 解码核心、日志、CLI、pybind 实现 | 不放置脚本/测试/临时产物 |
| `ffmpeg/` | NVIDIA FFmpeg 构建脚本 | 产物写入 `temp/ffmpeg/build/` |
| `test/` | 压测、容量/延迟探针、单路基准、工具脚本 | 默认可手动执行；不在其中放解码实现 |
| `skills/decoder-log-analysis/` | 诊断日志分析 skill 与离线报告脚本 | 脚本仅依赖 Python 标准库，带自测 |
| `docs/` | 使用、架构/结构、诊断、排障、测试报告、优化建议 | 不含真实流地址/口令/个人路径 |
| `build/` | 构建树与最终产物 | 生成物，`.gitignore` 已忽略 |
| `temp/` | 本地 FFmpeg 源码/产物与测试临时数据 | 生成物/私密数据，`.gitignore` 已忽略 |

### 命名与放置规则

| 对象 | 规则 | 示例 |
|---|---|---|
| 后端专属源码 | `nvidia_` 前缀 + 职责名 | `src/nvidia_decoder.cpp`、`src/py_nvidia_decoder_bind.cpp` |
| 共享产物 | 固定名兼容旧业务（不按分支改名） | `py_videodec.so`、`libvideodec-c++.so` |
| 脚本 | 按用途命名；测试脚本统一放 `test/` | `probe_nvidia_capacity.py`、`bench_single_decode.py` |
| 文档 | 仅放 `docs/` 或模块根 `README.md` | `docs/TEST_REPORT.md` |
| 本地数据/私密清单 | 放 `temp/` 并确保被 `.gitignore` 忽略 | `temp/rtsp_urls`（含凭据，不入库） |

### 必备文件与模块约定

| 文件 | 必需 | 说明 |
|---|---|---|
| `README.md` | 是 | 项目概览、快速开始、文档导航 |
| `CMakeLists.txt` / `build.sh` | 是 | 构建入口（cli/lib/py/all） |
| `docs/USAGE.md` | 是 | 依赖、构建、CLI/API、部署、环境变量、测试脚本 |
| `docs/ARCHITECTURE.md` | 是 | 架构、实现与项目结构说明（本文件） |
| `docs/OPTIMIZATION.md` | 是 | 有证据、可验收的优化建议与基线记录 |
| `docs/TEST_REPORT.md` | 是 | 变更/发布验证报告（按测试报告规范） |
| `ffmpeg/ffmpeg_build.nvidia.sh` | 是（硬解） | 生成带 nvdec/cuvid 的 FFmpeg 6.0 |

### 生成物、本地文件与忽略规则

- 生成物：`build/`（CLI、`.so`、CMake 构建树）、`temp/ffmpeg/build/`（FFmpeg 与 nv-codec-headers）、
  `captures/` / `test_captures/` / `logs/`；均已在 `.gitignore` 忽略。
- 本地私密文件：`temp/rtsp_urls`（真实 RTSP 地址含账号口令）已在 `temp/` 忽略范围；
  文档/报告不得复制其中地址、账号或私有 IP。
- 代码缓存/临时报告：`__pycache__/`、`reports_*`、本地 JSONL 日志不入库。

### 禁止事项

- 不得把生成物、真实 RTSP 地址/凭据、个人绝对路径写入仓库文档或提交；
- 不得在根目录散落临时脚本/笔记（临时数据放 `temp/` 且不入库）；
- 不得绕过 `build.sh`/`CMakeLists.txt` 的 FFmpeg 发现规则硬编码个人路径；
- 不得在未获要求时改动业务兼容产物名（`py_videodec.so`、`libvideodec-c++.so`）。

优化建议与基线记录见 [`OPTIMIZATION.md`](OPTIMIZATION.md)，测试与证据见 [`TEST_REPORT.md`](TEST_REPORT.md)。

## RTSP 打开与海康 openUrl

打开 RTSP 时**不设置 `allowed_media_types`**（FFmpeg 默认建全部轨）。
历史版本的 `py_videodec` 曾限制为 `allowed_media_types=video`，只 SETUP 视频轨，导致海康
openUrl 网关在 PLAY 阶段返回 500（网关要求 SDP 里所有轨都 SETUP 完才放行）。
本实现建双轨，PLAY 即放行；详见 [TROUBLESHOOTING.md](TROUBLESHOOTING.md) 2.1。

RTSP socket 超时使用 FFmpeg 6.x 的 `timeout` 选项（微秒，默认 5s）。

## 多路硬解与 GPU 选择

- `device_id` 对应 CUVID 的 `gpu` 选项（0 起，与 `nvidia-smi` 的 GPU index 一致），
  多卡时每路可指定不同 GPU：`RtspDecoder(url, ..., device_id=N)`。
- 与部分硬解后端不同，NVDEC 不需要为每路分配 `channel_id`；该参数仅为旧 API 兼容保留、被忽略。
- 并发会话上限由 GPU/驱动决定（部分 GeForce 驱动存在 NVDEC 会话限制）；超过时打开
  失败，`Auto` 回退软解。用 `test/probe_hw_concurrency.py --ladder` 实测本机上限。

## 后台解码线程、最新帧与断流重连

- **后台解码线程 + 最新帧槽**：每个 `RtspDecoder` 自带一个后台线程，全速
  `read_frame` + 转 BGR，把**最新帧**写入内部槽；`decode_frame()` 返回槽中最新帧
  （等帧时释放 GIL，多路互不饿死）。后台全速消费使 RTSP socket 不积压，因此
  **低频取帧（如每 0.5s 一帧）拿到的也是实时画面**。
  注意：`decode_frame()` 返回“最新帧”，低频调用会天然去重；若需逐帧处理请提高
  调用频率或按该语义调整上层逻辑。
  `target_fps>0` 时后台转换/发布按**固定到期节拍**限速（`next_due` 每 `1/target_fps`
  步进一次；首帧对齐到期时刻，落后超过一周期则重新对齐，不连发补帧），避免转换
  耗时逐帧叠加把输出间隔推长。
- **断流重连**在后台线程完成：断流后带退避（1s 起、封顶 5s）重连，重连预算由
  `timeout_reconnect` 推导（如 50 → 5 次）；预算耗尽后置 fatal，`decode_frame`
  抛 `RuntimeError`，交由上层指数退避整体重建解码器。本地文件 EOF 不重连，返回 `None`。
- 已修复/保留的健壮性设计：
  - `avcodec_receive_frame` 得到的帧 `av_frame_unref` 释放引用（否则长跑内存泄漏）；
  - 重连耗尽后不解引用空 `ifmt_`（改为走重连/抛异常）；
  - 断流重连带退避；`decode_frame`/`release` 加互斥锁（防并发释放崩溃）；
  - `avformat_network_init/deinit` 多实例引用计数；
  - **构造函数释放 GIL**：RTSP 打开/解码器初始化耗时较长，若持 GIL，多路同时构造会
    在 GIL 上串行排队，导致启动极慢甚至主线程饿死。
  - **预加载 numpy**：pybind11 的 numpy 接口懒初始化，多路并发首次取帧时若在后台线程
    首次 import numpy，CPython 导入锁与 GIL 会死锁；模块初始化时先 `import numpy` 规避。
- 日志：`PY_VIDEODEC_VERBOSE=1` 打印解码器信息；默认 FFmpeg 日志只保留 ERROR，
  避免多路重连时刷屏。

## 解码帧型与稀疏解码（decode_mode / sparse）

- `decode_mode=2`（或 `--keyframe-only` / py `decode_mode=2`）在**解复用层**只放行
  **关键帧及其后 `sparse_tail` 个 P 帧**，其余包直接丢弃，降低 NVDEC 解码/传输负载
  （每段仍从关键帧起解，参考链完整，不花屏）。`sparse_tail` 显式值即保留帧数；
  `<0` 时按 `N=ceil(target_fps×GOP)+1` 自动估算（首个 GOP 先只解关键帧）。
- `decode_mode=1`（仅 I/P，丢 B）通过 `skip_frame` 设置，主要对软解生效；CUVID 对
  `skip_frame` 的支持取决于 FFmpeg/驱动实现。

> 权衡：稀疏解码以“少解”换负载，但最新帧的新鲜度受 GOP 影响（tail 越小、丢弃段越长，
> 帧越旧）。低延迟优先的场景请用全解或较大的 `sparse_tail`；纯低频取帧（如 1fps）
> 可用稀疏以大幅降 NVDEC 占用。

## 出帧完整性修复

- **EOF flush**：NVDEC/CUVID 与软解均可能有延迟帧，`av_read_frame` 见 EOF 时不能直接
  关流，需送 `flush(NULL)` 并逐帧排空到 `AVERROR_EOF`（含 `EAGAIN` 重试）。
- **送包不丢包**：`avcodec_send_packet` 在“已有一帧待取”时会返回 `EAGAIN`；保留该包，
  先 `receive` 腾空再重试。
- **本地文件不设 `AVFMT_FLAG_NOBUFFER`**：该标志会让 mp4 带 B 帧码流按 PTS 而非 DTS
  顺序出包，硬解参考帧错乱大量丢帧。仅 RTSP 保留（低延迟）。
- **关键帧标记**：`last_packet_key()` 用“关键包后的第一帧”近似判定，兼容不填充
  `AVFrame.key_frame` 的解码器；`only_key_frame=1` 据此可用。
- **像素格式**：cuvid 默认输出 NV12（8bit）/ P010LE / P016LE（10/12bit）；`swscale`
  转换到 BGR24（Python）或 JPEG 编码器要求格式（CLI）。
