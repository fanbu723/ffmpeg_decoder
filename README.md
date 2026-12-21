# sophon_decoder — Sophon（BM1684X）VPU 硬解取帧工具

基于 FFmpeg 的取帧/解码工具，使用 **Sophon VPU 硬件解码器**（`h264_bm` / `hevc_bm`，
底层 BM1684X VPU + libsophon），解码本地视频或 RTSP 流，输出三种产物：

- **CLI**：`sophon_decoder`，命令行取帧并保存 JPEG（优先硬件 JPEG `jpeg_bm`）
- **共享库**：`libvideodec-c++.so`（`VideoDecoder` 核心，供 C++ 程序直接链接）
- **Python 模块**：`py_videodec`，沿用旧 `py_videodec` 的 `RtspDecoder` API

本分支（`sophon-ffmpeg`）与 `jetson-ffmpeg` 分支同构，差异只在硬件解码后端与 FFmpeg：

| 项目 | 昇腾版 | jetson-ffmpeg | sophon-ffmpeg（本分支） |
|------|--------|---------------|--------------------------|
| 硬解解码器 | `h264_ascend` / `h265_ascend` | `h264_nvmpi` / `hevc_nvmpi` | `h264_bm` / `hevc_bm`（Sophon VPU） |
| FFmpeg | 昇腾定制 | `ffmpeg_nvmpi_aarch64`（6.0） | **`/opt/sophon/sophon-ffmpeg-latest`（4.1.3-sophon，预装）** |
| 硬解输出像素格式 | 常为 NV12 | YUV420P | **NV12** |
| `AVFrame.key_frame` | 有效 | 未设置 | **恒为 1（不可用）→ 用 `pict_type==I`** |
| `avcodec_find_decoder()` | 返回软解/硬解 | 返回软解 | **返回硬解**；软解必须按名找 |
| RTSP 超时选项 | `stimeout` | `timeout`（6.0） | **`stimeout`（4.1，微秒）** |
| `device_id` / `channel_id` | 设备/通道 | 忽略 | `sophon_idx` / `core_idx` |
| JPEG 编码 | 软/硬 | 软 mjpeg | **硬件 `jpeg_bm`（JPU），失败回退 mjpeg** |

## 功能特性

- 优先 bm 硬解（`h264_bm`/`hevc_bm`），找不到硬解/打开失败时自动回退软解（Auto）
- 支持本地视频文件与 RTSP 流（`rtsp://` / `rtsps://`），断流自动重连（带退避）
- CLI 按保存时刻命名图片：`YYYYMMDD_HHMMSS_mmm_seq.jpg`，默认走硬件 JPEG
- py 模块后台线程持续消费流（socket 不积压），`decode_frame()` 返回**最新一帧**（BGR numpy）
- **关键帧锚定稀疏解码**（`decode_mode=2` / CLI `--key-only`）：解复用层全速读包但只把
  关键帧（+可选 `--sparse-tail N` 个 P 帧）送进解码器，低频取帧时解码量降到约 1/GOP，
  同时 socket 不积压、延迟不随并发/时长爬升
- `only_key_frame` 用 `AVFrame.pict_type==I`（bm 实测准确）过滤，不依赖失真的 `key_frame`

## Sophon 平台适配要点

这些是本分支与 jetson 版最关键的行为差异，均已在本机 BM1684X 上实测验证：

1. **解码器名与像素格式**：`h264_bm` / `hevc_bm`，输出 `AV_PIX_FMT_NV12`；
   mpeg4/mpeg2/vp8/vp9 无 bm 硬解，自动回退软解。
2. **`key_frame` 不可用**：bm 把每一帧 `AVFrame.key_frame` 都置 1（实测 249 帧全为 1），
   关键帧判定改用 `AVFrame.pict_type == AV_PICTURE_TYPE_I`（实测 I 帧数与关键包数一致）。
3. **软解回退必须按名查找**：本平台 `avcodec_find_decoder(AV_CODEC_ID_H264)` 返回的就是
   `h264_bm`；`--sw` / 软解回退用 `avcodec_find_decoder_by_name("h264"/"hevc")`。
4. **`enable_cache=1` 是性能关键**：bm 解码输出帧默认在非缓存(dma/ion)内存，CPU 读一帧做
   swscale 转换，1080p NV12→BGR24 需 **~437ms**；置 `enable_cache=1` 后降到 **~63ms（7×）**。
   本仓库默认开启，可用 `SOPHON_DEC_CACHE=0` 关闭做对比。
5. **RTSP 超时用 `stimeout`**：Sophon FFmpeg 4.1 的 `timeout` 是 listen 模式等待入连接的超时，
   设它会进入 listen 模式直接失败；socket I/O 超时是 `stimeout`（微秒）。
6. **解码器有内部帧延迟**（实测约 6 帧）：EOF/断流需送 NULL flush 取尾帧。
7. **`handle_packet_loss=1`**：稀疏/丢包后参考链不连续时仍能继续解码，已默认开启。
8. **libsophon 日志**：`so addr / vpu firmware / VERSION` 等行由 libbmvideo 直接打印到
   stdout（`bmlib_log_set_level` 无法抑制），每开一路会出现一次，属正常现象。
9. **硬件 CSC（bmcv）**：NV12 → BGR24/RGB24 默认走 bmcv VPP 核（`bmcv_image_vpp_convert`，
   同时完成缩放），CPU 只做 H2D/D2H 拷贝；实测 1080p 每帧 **7.5ms**，而 swscale **62.7ms**。
   源/目标尺寸为奇数、目标行跨度不能被 3 整除等场景自动回退 swscale；
   `SOPHON_DEC_CSC=sws` 可强制全部走 swscale（排障/对比）。

## 依赖

- **FFmpeg**：Sophon 官方预装 `sophon-ffmpeg-latest`（本项目实测 `sophon-ffmpeg_0.12.0`，
  FFmpeg 4.1.3，`libavcodec 58.35.100`，含 `h264_bm/hevc_bm/jpeg_bm`）
- **libsophon**：BM1684X 运行时（本项目实测 `libsophon-0.5.1`，头部/库在
  `/opt/sophon/libsophon-current`）
- CMake >= 3.10，GCC（C++14）
- py 模块额外需要：`python3-dev`、`python3-numpy`、`pybind11>=2.6`（含 `py::module_`；
  本机 Python 3.8 可用 `pip install 'pybind11==2.13.6'`）

可用 `FFMPEG_ROOT` 环境变量或 `-DFFMPEG_ROOT=...` 覆盖 FFmpeg 路径。
构建产物带 `rpath` 指向 FFmpeg 与 libsophon 的库目录，运行时一般无需额外配置。

先做环境自检：

```bash
bash ffmpeg/check_sophon_env.sh
```

## 构建

Sophon 的 FFmpeg 与 libsophon 由官方 SDK 预装，**在设备上直接原生编译**（无需容器、
无需自行编译 FFmpeg）：

```bash
bash build.sh           # 默认 cli
bash build.sh cli       # CLI：build/sophon_decoder + build/libvideodec-c++.so
bash build.sh lib       # 只构建共享库：build/libvideodec-c++.so
bash build.sh py        # Python 模块：build/py_videodec.so + 共享库
bash build.sh all       # cli + py

# 指定 FFmpeg / pybind11（若 pybind11 装在自定义路径）：
FFMPEG_ROOT=/opt/sophon/sophon-ffmpeg-latest \
PYTHONPATH=/path/to/pybind11-prefix \
bash build.sh all
```

构建树在 `build/cpp`、`build/py`，最终产物统一输出到 `build/`。

构建同时导出 `compile_commands.json`（`-DCMAKE_EXPORT_COMPILE_COMMANDS=ON`）；
仓库根的 `.clangd` 与 `src/python/.clangd` 已分别指向 `build/cpp`、`build/py`，
clangd（Zed / VS Code / 命令行）可直接得到准确的补全、跳转与诊断。
编辑器侧需自备 clangd：`sudo apt install clangd-18`（arm64 上 Zed 无法自动下载）。

## 快速开始

```bash
# CLI：本地文件，每秒存 1 张到 captures/
./build/sophon_decoder -i video.mp4

# CLI：RTSP 流，强制 bm 硬解
./build/sophon_decoder -i rtsp://127.0.0.1:8554/live --hw -v

# CLI：只解关键帧（低频取帧最省）
./build/sophon_decoder -i rtsp://ip/live --key-only

# Python 模块
export PYTHONPATH="$PWD/build:$PYTHONPATH"
python3 - <<'PY'
import py_videodec
d = py_videodec.RtspDecoder("rtsp://127.0.0.1:8554/live", target_fps=1.0,
                                  decode_mode=2)      # 2=仅关键帧稀疏
frame = d.decode_frame()      # numpy uint8 BGR (H,W,3)，空帧 None
print(None if frame is None else frame.shape, d.decoder_name(), d.used_hw())
d.release()
PY
```

## CLI 参数

| 参数 | 说明 | 默认值 |
|------|------|--------|
| `-i, --input` | 输入：本地视频文件 或 `rtsp://` 地址 | 必填 |
| `-o, --output` | 图片保存目录（自动创建） | `captures` |
| `-f, --interval` | 保存间隔（墙钟秒），`0` = 每帧保存 | `1` |
| `-n, --max` | 最多保存张数，`0` = 不限 | `0` |
| `-q, --quality` | JPEG 质量 1-31，越小越清晰 | `2` |
| `-t, --transport` | RTSP 传输协议（`tcp` / `udp`） | `tcp` |
| `--hw` | 强制 bm 硬解 | 关闭 |
| `--sw` | 强制软解（对比验证用） | 关闭 |
| `--device-id` | Sophon 设备索引（`sophon_idx`，SoC 恒 0） | `0` |
| `--core-id` | VPU 解码核 `core_idx`（1684X 最大 1，`-1`=自动） | `-1` |
| `--key-only` | 只解关键帧（解复用层丢弃非关键包） | 关闭 |
| `--sparse-tail` | 稀疏模式下每个关键帧后额外解的 P 帧数 | `-1`（自动） |
| `-v, --verbose` | 显示解码器等详细信息 | 关闭 |
| `-h, --help` | 显示帮助 | — |

> CLI 的 `-f` 用的是**保存时刻（wall clock）**，不是视频时间轴。

## Python 模块：py_videodec

```python
import py_videodec

decoder = py_videodec.RtspDecoder(
    url,
    decoder_type=0,
    timeout_reconnect=50,
    target_fps=1.0,        # 后台转 BGR/送槽限速；0 = 不限速
    only_key_frame=0,      # 1 = 只返回关键帧（按 pict_type==I）
    device_id=0,           # bm sophon_idx（SoC 恒 0）
    output_width=0,        # 0 = 源尺寸
    output_height=0,       # 0 = 源尺寸
    channel_id=-1,         # bm core_idx（>=0 时生效）
    decode_mode=-1,        # 0=全解 1=仅I/P(软解生效) 2=仅关键帧(解复用层稀疏)
    sparse_tail=-1,        # decode_mode=2 时：-1=自动(按 target_fps×GOP)，>=0=手动
)
frame = decoder.decode_frame()   # numpy uint8 BGR (H,W,3)；空帧 None；重连耗尽抛 RuntimeError
decoder.release()
```

实现要点：

- 构造函数内释放 GIL，几十路并发构造不会在 GIL 上串行排队。
- 后台线程持续 `read_frame` 全速消费，socket 不积压；`decode_frame()` 返回最新帧槽。
- 后台转 BGR 用 **deadline 限速**（含稀疏模式）：稳定交付 `target_fps`，不会超发；
  稀疏模式如需恢复旧行为可设 `PY_VIDEODEC_PACE_SPARSE=0`。
- 转换走 `convert_into()` 直写交接缓冲（零中间拷贝），缓冲池上限 1 块，内存有界。
- 关键帧过滤依赖解码核心的 `last_packet_key()`（bm 走 `pict_type==I`）。

运行时调度开关（默认全部关闭，仅线程 profile / 68m 同源 A/B 时开启）：

| 环境变量 | 默认 | 说明 |
|---|---|---|
| `PY_VIDEODEC_WORKER_NAME` | 关 | `1`/`true` 时 worker 线程名设为 `vdec_<channel_id或序号>`，便于 `top -H`/perf 归因 |
| `PY_VIDEODEC_WORKER_NICE` | 不设置 | `-20..19` 整数，对 worker 线程调用 `setpriority`；无权限时只告警一次不退出 |
| `PY_VIDEODEC_WORKER_CPUS` | 不设置 | CPU 列表（`0-3`）或分组（`0-3;4-7`，按 `channel_id`/序号轮转选择），限制 worker 亲和性 |
| `PY_VIDEODEC_PHASE_STAGGER` | 关 | `1`/`true` 时按 `channel_id`/序号在 `[0, 1/target_fps)` 内均匀错开初始发布相位 |
| `PY_VIDEODEC_ZEROCOPY_OUT` | 开 | `0`/`false` 时回退旧拷贝路径；默认行跨度紧凑时 `decode_frame()` 直接返回池内缓冲的 numpy view（省每帧约 6MB memcpy） |

## 诊断日志（默认关闭）

CLI 和 Python 模块共用一套 JSONL 诊断日志（`decoder.cpp` + worker 合并输出），默认完全关闭：

| 环境变量 | 默认 | 说明 |
|---|---|---|
| `SOPHON_DEC_LOG` | `off` | `off` / `summary`（每秒汇总）/ `frames`（逐帧 JSONL + 每秒 summary） |
| `SOPHON_DEC_LOG_INTERVAL` | `1.0` | summary 周期（秒） |
| `SOPHON_DEC_LOG_SAMPLE` | `1` | frames 模式每 N 帧输出一条（1=每帧） |
| `SOPHON_DEC_LOG_SLOW_MS` | `0` | 慢帧阈值（本地端到端 ms）；>0 时未命中采样也输出该帧 |
| `SOPHON_DEC_LOG_FILE` | 空 | 输出文件（追加写），空=stderr；**建议指定文件**避免与普通 stderr 日志交错 |

```bash
SOPHON_DEC_LOG=summary SOPHON_DEC_LOG_FILE=/tmp/dec.jsonl \
  ./build/sophon_decoder -i "rtsp://..." -f 2

# Python 模块同样生效（每 10 帧采一帧，慢于 200ms 必出）
SOPHON_DEC_LOG=frames SOPHON_DEC_LOG_SAMPLE=10 SOPHON_DEC_LOG_SLOW_MS=200 \
  SOPHON_DEC_LOG_FILE=/tmp/dec_frames.jsonl PYTHONPATH=$PWD/build python3 app.py
```

主要字段：

- **帧标识**：`kind=frame`、`inst/pid`、`seq`、`pts/pts_ms`、`type`（I/P/B/S）、`key`、`pkt_size`、`epoch`（重连计数）。
- **时间与延迟**：`arr_wall_ms`（包到达墙钟）、`demux_wait_ms`、`pkt_iat_ms`、`pkt_delta_ms`、`pkt_jitter_ms`、`send_to_recv_ms`、`decode_call_ms`、`loop_ms`、`conv_ms/conv_path`（bmcv/sws）、`encode_ms/write_ms/save_ms`（CLI）、`local_e2e_ms`、`slot_age_ms`、`consumer_wait_ms`。
- **网络/播放进度**：`pkt_drift_ms`、`dec_drift_ms`、`decoded_media_rate`（直播流用，1.0=跟上实时；绝对偏移无意义，看是否持续增长/小于 1）。
- **挤压与背压**：`inflight/inflight_max`（近似已送包-已收帧，bm 正常约 6）、`send_eagain`、`pkt_gap`（>max(2×帧间隔,100ms) 的间隔计数）、`pts_map_miss`、`sparse_dropped`、`pacing_skip/pacing_late_reset`、`key_filtered`、各类 `*_fps`、`in`/`drop` 计数。
- **消费端**：`consumer_calls`、`consumer_missed_frames`、`consumer_seq_gap_max`、`slot_age_ms`、`consumer_wait_ms`。
- **上下文**：`src`（已脱敏 `***@`）、`decoder`、`hw`、`core`、`decode_mode`、`target_fps`、`sparse_tail`、`vpu`（`/proc/vpuinfo` 各核 `links/inst/long`）、`cpu_pct`、`gop_ms`、`reconnect`。

判定速查：

1. `demux_wait` 尖峰/明显大于正常帧间隔（实时流正常约等帧间隔，25fps≈40ms）、`pkt_iat` p95/max 大、`pkt_gap` 多；`inflight`≈6 稳定、`send_to_recv` 稳定、VPU 空闲 → **网络/源端**。
2. `demux_wait` 低、`dec_drift` 持续增长、`decoded_media_rate < 1`；`inflight` 升高、`send_eagain` 增加、`send_to_recv` 增长；VPU `inst/long` 接近 100% → **硬件解码来不及**。
3. `conv_ms/loop_ms` 高、`pacing_late_reset` 增加、CPU 高；VPU 不高 → **本地转换/worker 瓶颈**（`inflight` 随后也会升高，别误判成解码慢）。
4. `consumer_seq_gap_max > 1` 持续而 `slot_age_ms` 小 → **消费端慢但最新帧语义已吸收（丢旧帧）**；`slot_age_ms` 高先查 worker 发布频率、`target_fps`、调度/锁，不要直接归因消费端。
5. `decode_mode=2` + `gop_ms`/`slot_age` 呈 GOP 周期、`dec_drift` 稳定 → **稀疏/GOP 固定延迟**。
6. `hw=false` → **回退软解**（看 `decoder` 是否 `hevc`/`h264`）。
7. 所有本地指标正常但 OSD 端到端仍高且稳定 → **摄像头/NVR 编码缓冲或 GOP**（需源侧配合；本日志的 `local_e2e_ms` 不包含摄像头→应用前的延迟）。

分析流程与报告格式见 `skills/decoder-log-analysis/SKILL.md`，固定报告模板见 `skills/decoder-log-analysis/references/gt06-report-template.md`（输出到 `reports/<JSONL 基名去掉 .jsonl>_gt06_report.md`），字段口径与可复制读取片段见 `skills/decoder-log-analysis/references/sophon-dec-log.md`。

自动生成分析报告草稿（仅需 Python 3 标准库；`--app-log` 可解析相机映射与“解码2fps 出图间隔”）：

```bash
# 基础：summary/frames JSONL -> Markdown
python3 skills/decoder-log-analysis/scripts/analyze_decoder_log.py \
  /tmp/dec_frames.jsonl -o /tmp/dec_report.md

# 关联应用日志并聚焦相机 5（或 --focus-channel 1401 / --focus-inst 3）
python3 skills/decoder-log-analysis/scripts/analyze_decoder_log.py \
  /tmp/dec_frames.jsonl --app-log /path/nofar-ai-box.log \
  --focus-camera 5 -o /tmp/dec_report.md

# 脚本自测
python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py
```

## 实测（本机 BM1684X，libsophon 0.5.1 + sophon-ffmpeg 0.12.0）

以下为 `test/python/probe_sophon_capacity.py` 对 `temp/rtsp_urls`（16 路真实流）
与本机同一摄像头重复开流测得，供容量规划参考。

### 1) 码流信息（16 路真实流）

- 编码统一为 **HEVC Main / 1920×1080 / 25fps**。
- GOP：远端（`221.226.147.226:6655`，12 路）约 **2.0–3.1s**；本地（`192.168.2.32:8554`，4 路）约 **0.39–1.03s**。
- 码率（6s 包统计）：**0.15–4.1 Mbps/路**；12 路远端合计约 **23.6 Mbps**。

```bash
python3 test/python/probe_sophon_capacity.py info --urls temp/rtsp_urls --json info.json
```

### 2) 解码吞吐（本地文件，单会话）

| 分辨率 | 硬解吞吐 |
|--------|----------|
| 1280×720 | ~327 fps |
| 1920×1080 | ~182 fps |
| 3840×2160 | ~53 fps |

### 3) 延迟

`decode_frame()` 在 `enable_cache=1` 后约 **5–9ms**（swscale 63ms 仅在真正转换时发生）。
端到端用画面 OSD 水印时间与本机保存墙钟比对（含摄像头编码+网络+解复用缓冲+解码+转 BGR；
经 ISAPI 比对摄像头与本机时钟基本一致，偏差 <1s）：

| 模式 | 首帧耗时 | 端到端 raw 均值 | 说明 |
|------|----------|-----------------|------|
| `decode_mode=0`（全解码）`target_fps=1` | ~1.1s* | **2.24s**（本地） | 全解码、每秒转 1 帧；延迟最稳 |
| `decode_mode=0`（全解码）`target_fps=2` | ~0.58s* | **2.04s**（本地） | 每秒转 2 帧；全解码延迟相差在 OSD 量化范围内 |
| `decode_mode=2`（稀疏）`target_fps=1` | ~0.27s | **2.37s**（本地）1.98s（远端） | 自动 tail，接近全解码；远端按 GOP 有 ±1s 抖动 |
| `decode_mode=2` + `target_fps=0`（只关键帧） | ~0.26s | **3.44s**（本地） | 最省解码，但多等 1–2 个 GOP |
| ffmpeg CLI 单帧取图（基线） | — | ~3.0s | 说明 ~3s 主要来自摄像头/NVR 侧 |

\* `target_fps` 会限制后台转 BGR 的最小间隔，首帧最多等 `1/target_fps` 秒（`target_fps=0` 时约 0.1s）。
结论：**本方案解码管线额外约 0.2–0.4s**（VPU ~6 帧延迟 + 转换），其余为摄像头/NVR 编码与缓冲。
尾帧/断流 flush 会补齐 VPU 管线内约 6 帧。

```bash
# 需要 cv2 + rapidocr_onnxruntime（可用 --no-ocr 跳过 OCR）
PYTHONPATH="$PWD/build:$PWD/temp/pylibs" python3 test/python/probe_sophon_capacity.py \
    latency --url "rtsp://..." --saves 25 --decode-mode 0 --target-fps 1
```

### 4) 并发容量：全解码（`decode_mode=0`）

> 本节数值为**第 1 组优化前**的基线；优化后 16/32 路复测数据见第 8 节。

**（a）全解码 + 低频出图（`target_fps=1`）**——VPU 解码全部帧，每秒只转 1 帧 BGR：

| 路数 | 每路交付 fps | CPU（8 核合计） | 进程 RSS | 每路内存 | 线程 | fd |
|------|--------------|-----------------|----------|----------|------|----|
| 8    | 1.08         | 83%             | 256 MB   | 27.9 MB  | 32   | 14 |
| 16   | 1.09         | 171%            | 487 MB   | 28.4 MB  | 56   | 22 |
| 24   | 1.10         | 276%            | 682 MB   | 27.1 MB  | 80   | 30 |
| 32   | 1.11         | 401%            | 963 MB   | 29.1 MB  | 104  | 38 |

**（a'）全解码 + 每秒 2 帧（`target_fps=2`）**：

| 路数 | 每路交付 fps | CPU（8 核合计） | 进程 RSS | 每路内存 | 线程 | fd |
|------|--------------|-----------------|----------|----------|------|----|
| 8    | 2.00         | 139%            | 256 MB   | 28.0 MB  | 32   | 14 |
| 16   | 2.00         | 302%            | 508 MB   | 29.7 MB  | 56   | 22 |
| 24   | 2.04         | 479%            | 651 MB   | 25.8 MB  | 80   | 30 |
| 32   | 2.00         | 747%            | 971 MB   | 29.3 MB  | 104  | 38 |
| 36   | 2.00         | 772%            | 1038 MB  | 27.9 MB  | 116  | 42 |
| 40   | 1.88（1.65..2.06，28/40 达标）| 780% | 1301 MB | 31.7 MB | 128 | 46 |

- `target_fps=2` 时每路 swscale 成本翻倍（2×63ms/s），**CPU 拐点约 36 路**（772%），
  40 路开始有通道跌破 2fps。
- **真实 16 路不同流**：`target_fps=2` 下 16/16 成功，2.00fps/路，CPU 273%，RSS 468MB（27.2MB/路）。

**（b）VPU 全解码聚合吞吐上限**（`test/cpp/multi_decode.cpp`，每路独立线程只解码不转换）：

| 路数 | 聚合帧率 | 每路 fps | 说明 |
|------|----------|----------|------|
| 1    | 26.9     | 26.9     | 源实际约 27fps |
| 8    | 307      | 38.4     | —— |
| 16   | 653      | 40.8     | —— |
| 24   | 930      | 38.8     | —— |
| 32   | 916      | 28.6     | **仍不低于源帧率** |
| 40   | 898      | 22.5     | 开始低于 25fps |
| 48   | 884      | 18.4     | —— |
| 56   | 868      | 15.5     | —— |

→ **VPU 全解码上限约 900fps 聚合**：1080p@25 约可满帧率解 **32–36 路**；
更高路数时每路帧率线性下降（40 路 ≈22fps、48 路 ≈18fps、56 路 ≈15fps）。

**（c）全帧率 BGR（`target_fps=0`，每帧都转 BGR）**——瓶颈在 **CPU 上的 swscale
NV12→BGR24（63ms/帧）**，而非 VPU：

| 路数 | 每路 fps | CPU（8 核合计） |
|------|----------|-----------------|
| 2    | 15.0     | 214%            |
| 4    | 14.5     | 428%            |
| 6    | 13.4     | 628%            |
| 8    | 12.1     | 786%            |

单路最多约 15fps；8 路合计约 96fps。需要每路 25fps 时建议：降低 `output_width/height`
（例如 640×360 可大幅降 CPU），或后续用 bmcv 硬件 CSC 替代 swscale。

### 5) 并发容量：稀疏取帧（`decode_mode=2`, `target_fps=1`）

> 本节数值为**第 1 组优化前**的基线；优化后 16/32 路复测数据见第 8 节。

同一本地摄像头重复开流，隔离网络带宽：

| 路数 | 每路交付 fps | CPU（8 核合计） | 进程 RSS | 每路内存 | 线程 | fd |
|------|--------------|-----------------|----------|----------|------|----|
| 8    | 2.18         | 138%            | 252 MB   | 27.4 MB  | 32   | 14 |
| 16   | 2.26         | 292%            | 513 MB   | 30.0 MB  | 56   | 22 |
| 24   | 2.18         | 425%            | 682 MB   | 27.1 MB  | 80   | 30 |
| 32   | 2.17         | 571%            | 1084 MB  | 32.9 MB  | 104  | 38 |
| 40   | 2.13         | 745%            | 1170 MB  | 28.4 MB  | 128  | 46 |
| 48   | 1.91（43 路开流成功）| 767%    | 1386 MB  | 31.5 MB  | 137  | 49 |
| 56   | 1.45（55 路开流成功）| 764%    | 1735 MB  | 31.0 MB  | 173  | 61 |

- **稀疏模式 CPU 拐点约 40 路**：40 路仍能维持 ~2.1fps/路（每路约 1 个关键帧间隔转一次），
  CPU 745%（8 核接近打满）；再加到 48+ 每路帧率下降。>40 路时还会撞到摄像头/NVR 的
  并发会话上限（瞬时开流失败）。
- **真实 16 路不同流**：16/16 开流成功，每路 ~1.6–1.9fps，CPU 225%，RSS 513MB。
- **每路内存约 27–33MB**（1080p，含一个 1080p BGR 帧槽 6MB）；另有进程基线 ~70–130MB。

### 6) 模式选择建议

| 场景 | 推荐 | 理由 |
|------|------|------|
| ≤32 路、要求低延迟/稳定 | `decode_mode=0` + `target_fps=1..2` | 延迟最低且稳定，VPU 富余，CPU 更低 |
| 路数多（40+）、低频取图 | `decode_mode=2` + `target_fps=1..2` | 只解关键帧(+tail)，解码量降到 ~1/GOP |
| 只需关键帧、延迟可容忍 1–2 GOP | `decode_mode=2` + `target_fps=0` | 解码量最小，但延迟最高 |
| 消费端要每路 25fps BGR | `decode_mode=0` + `target_fps=0` | 默认 bmcv 硬件 CSC：单路 1080p 可达 26fps；8 路约 23fps/路，16 路约 11fps/路（CPU 满） |

### 7) 与业务预编译库 `libvideodec-c++.so` 对比

业务侧 `nfr-alg-rt` 自带的 Sophon 预编译解码库（`/data/dongfan/nfr-alg-rt/api/libs/sophon/cpp-libs/`；
与本次构建产物同名，但 ABI 不同）用 `test/cpp/ref_videodec_probe.cpp` 同口径压测（同一本地摄像头，
只填 `target_fps=1`、`only_key_frame=0`）：

| 路数 | 每路 fps | CPU(8核) | RSS | 每路内存 | 线程 | fd |
|------|----------|----------|-----|----------|------|----|
| 8    | 1.04     | 15%      | 35 MB  | 3.1 MB | 9  | 19 |
| 16   | 1.04     | 32%      | 62 MB  | 3.2 MB | 17 | 27 |
| 24   | 1.03     | 47%      | 81 MB  | 3.0 MB | 25 | 35 |
| 32   | 1.04     | 67–73%   | 102 MB | 2.9 MB | 33 | 43 |

与本仓库实现（`decode_mode=0` + `target_fps=1`）对照：

| 指标（32 路） | 业务预编译 `libvideodec-c++.so` | 本仓库构建 `libvideodec-c++.so` |
|---------------|-----------------------------|-------------------------------|
| 每路交付 fps  | 1.04                        | 1.11                          |
| CPU（8 核）   | 67–73%                      | 401%                          |
| RSS           | 102 MB（~2.9 MB/路）        | 963 MB（~29 MB/路）           |
| 线程          | 33                          | 104                           |
| fd            | 43                          | 38                            |
| 端到端 raw 延迟（同源交替 A/B） | 2.80–3.12s | 1.78–2.32s |

差异原因与结论：

1. **色彩转换**：预编译库返回的 `cv::Mat` 为 `CV_8UC3` 1920×1080（6.2MB），由 Sophon
   OpenCV 的 `cv::Mat::create(AVFrame*)` 生成，判断走的是 **bmcv 硬件 CSC**，CPU 极低；
   本仓库用可移植的 **swscale 软件转换（63ms/帧）**，CPU 高约 5×。
2. **内存口径**：预编译库 Mat 很可能由 bmcv/设备内存支撑，`REF_PROBE_TOUCH=1` 逐页读取后
   RSS 仍只有 ~3MB/路；本仓库在 CPU 内存保留 NV12 帧 + 一个 1080p BGR 槽（6MB），故 RSS 高。
3. **延迟**：预编译库 raw 延迟比本仓库高约 0.9s，其抖动极小（±60ms），呈现“先 sleep 到下一
   个 1s tick 再返回上一帧”的特征；本仓库转换后立即交付，延迟更低但相位抖动更大。
4. **节流精度**：预编译库 `target_fps≥1` 均被钳到约 1fps（`target_fps=0.5` 才能得到 0.54fps），
   且用秒级 `time()` 做节流，远端 2s GOP 流实测只有 0.39fps；本仓库用微秒计时，远端也能稳定 ~1fps。
5. **ABI 注意**：该 `.so` 的真实 ABI 与 `api/include/cpp/videodec.h` 声明不一致：
   - `int InitRtspClientInstance(const char* url, void** ppHandle, int decoder_type,
     int timeout_reconnect, float target_fps, bool only_key_frame, int device_id)`，
     返回 0=成功，**句柄通过第二个参数带回**；
   - `int GetOneFrameMatDataFromInstance(void* handle, cv::Mat& frame)`，0=拿到新帧；
   - `int DestoryRtspClientInstance(void** ppHandle)`，销毁并把 `*ppHandle` 置空。
   `test/cpp/ref_videodec_probe.cpp` 已按真实 ABI 实现，可直接复测。

**优化方向（已落地，见第 9 节）**：把 `VideoDecoder::convert_into()` 的 swscale 换成
bmcv 硬件 CSC 后，32 路稀疏 CPU **206% → 80%**，单路 1080p 全帧率 BGR **15.6fps → 26fps**，
已不再依赖降分辨率。

### 8) 已落地的性能优化（第 1 组）

| # | 优化 | 改动 | 优化前 → 优化后（实测） |
|---|------|------|--------------------------|
| 1 | **并行开流** | `test/python/decoder_utils.py` 的 `open_many()`；容量探针改用并发构造 | 16 路开流 **15.5s → 1.2s**；32 路 **31s → 1.5s** |
| 2 | **稀疏 deadline 限速** | 后台转 BGR 改用绝对截止时间调度（不再给稀疏模式关限速） | 32 路稀疏 CPU **571% → 287%**；16 路 **292% → 140%**；交付稳定 ~1.15fps（原 2.2fps 超发） |
| 3 | **convert_into 零中间拷贝** | `VideoDecoder::convert_into()` 直写调用方缓冲；py 模块用 O(1) 交换 + 1 块缓冲池 | 每帧少 1 次 6MB 拷贝；32 路 RSS **1084MB → 764MB**（32.9 → **22.9MB/路**） |
| 4 | **编译优化** | CMake 默认 `CMAKE_BUILD_TYPE=Release`（-O3 -DNDEBUG） | 自有代码去掉 -O0；1080p 全帧率 BGR 14.8 → **16.0fps** |

优化后 16/32 路复测（同一本地摄像头，1080p HEVC）：

| 配置 | 路数 | 每路 fps | CPU(8核) | RSS | 每路内存 | 开流 |
|------|------|----------|----------|-----|----------|------|
| 稀疏 `target_fps=1` | 16 | 1.16 | 140% | 494MB | 28.9MB | 1.2s |
| 稀疏 `target_fps=1` | 32 | 1.15 | **287%** | **764MB** | **22.9MB** | 1.5s |
| 全解码 `target_fps=1` | 16 | 1.11 | 180% | 494MB | 28.9MB | 1.2s |
| 全解码 `target_fps=1` | 32 | 1.13 | 434% | 741MB | 22.1MB | 1.5s |

延迟回归（同源交替 A/B）：稀疏限速 vs 不限速端到端 raw **3228ms vs 3280ms**，基本无差异且抖动更小；
全解码 `target_fps=1` 仍为 ~2.0s。若需要恢复“稀疏不限速”旧行为，可设 `PY_VIDEODEC_PACE_SPARSE=0`。

接入建议：

```python
from decoder_utils import open_many   # test/python/decoder_utils.py
# 启动阶段并发开流（构造期已释放 GIL，可线性加速）
decoders, errors = open_many(urls, decoder_type=0, timeout_reconnect=50,
                             target_fps=1.0, decode_mode=2)
```

### 9) 已落地的性能优化（第 2 组）：bmcv 硬件 CSC

第 1 组把自有代码的拷贝/调度成本降下来后，1080p 全帧率 BGR 的瓶颈就只剩
`swscale` 的 63ms/帧。第 2 组把 NV12→BGR/RGB 的转换交给 **bmcv VPP 核**
（`bmcv_image_vpp_convert`，一次完成 CSC + 缩放），CPU 只负责 H2D/D2H 拷贝。

单帧微基准（1920×1080 NV12→BGR24，内容无关；`test/cpp/bmcv_csc_bench.cpp`）：

| 路径 | 耗时 | 说明 |
|------|------|------|
| swscale `SWS_BILINEAR` | **62.7 ms** | 纯 CPU |
| bmcv（H2D 2.2 + VPP 0.74 + D2H 4.6） | **7.5 ms** | 约 8.4×（其中拷贝已接近内存带宽下限：6.2MB memcpy 3.3ms） |

> 为什么不零拷贝：bm 硬解输出的 `AVFrame` 确实是设备内存（`bm_mem_vir_to_phy` 成功），
> 但本机 libsophon 0.5.1 的 `bm_image_attach()` 对 NV12 多平面格式内部 plane1 地址未填，
> VPP 会报 `device memory should between 0x100000000 and 0x4ffffffff`（convert=6）。
> 因此保留 H2D/D2H；若后续 libsophon 修复 attach，可直接省掉这两次拷贝。

同源 A/B（同一批 16 路真实 HEVC 流，只切换 `SOPHON_DEC_CSC`）：

| 场景 | 路径 | 每路 fps | CPU(8核) | RSS | 每路 RSS |
|------|------|----------|----------|-----|----------|
| 单路全帧率 1080p | swscale | 15.6 | 107% | — | — |
| 单路全帧率 1080p | **bmcv** | **26.0** | **31%** | — | — |
| 8 路全帧率 | bmcv | 23.2 | 638% | 260MB | 28.5MB |
| 16 路全帧率 | swscale | 6.26 | 751% | 554MB | 32.7MB |
| 16 路全帧率 | **bmcv** | **11.34** | 673% | 563MB | 33.1MB |
| 16 路稀疏 tf=1 | swscale | 0.87 | 105% | 443MB | 25.6MB |
| 16 路稀疏 tf=1 | **bmcv** | 0.89 | **39%** | 430MB | 24.9MB |
| 32 路稀疏 tf=1 | swscale | 0.88 | 206% | 803MB | 24.1MB |
| 32 路稀疏 tf=1 | **bmcv** | 0.91 | **80%** | 762MB | 22.8MB |

延迟（`decode_mode=0`, `target_fps=0`, OSD 水印）：端到端估计 **1367ms**（raw 均值 1867ms，
n=10），优于第 1 组的 2.0–2.24s——转换从 63ms 降到 7.5ms，后台线程更不容易落后。

正确性：bmcv 输出与 swscale 输出逐像素对比，**均值差 1.55/255、最大 20、|差|>8 的像素占 0.09%**
（VPP 用 BT.601，与现有 `sws_getContext` 默认矩阵一致），不影响检测/分析。

其他实现细节：

- 只接管 `NV12 → BGR24/RGB24`；软解 YUV420P、JPEG 用的 YUVJ420P 仍走 swscale。
- 源/目标宽高必须为偶数，且目标行跨度（32 字节对齐）需为 3 的整数倍；否则自动回退。
  （如 641×361 输出会走 swscale，已验证不崩。）
- 每路独立 `bm_handle_t`，VPP 与 H2D/D2H 可多线程并行；初始化失败/运行失败后本次会话
  永久回退 swscale，不影响可用性。
- 编译开关 `-DSOPHON_DEC_WITH_BMCV=OFF` 可构建纯 swscale 版本；运行时 `SOPHON_DEC_CSC=sws`
  可强制回退（排障/对比）。

设备内存（ion heap，`/sys/kernel/debug/ion/*/summary`）：

- **NPU heap（bmcv 图像）**：实测 1 路 9,334,784 B、4 路 37,339,136 B → **约 9.3MB/路**
  （1080p NV12 3.1MB + BGR 6.2MB）。这部分不计入进程 RSS。
- **VPU heap（bm 解码器帧池）**：1 路 68.2MB、4 路 201.7MB、16 路 592.9MB →
  约 **36MB/路 + 18MB 进程底噪**（与是否启用 bmcv 无关）。
- 合计设备内存约 **45MB/路**（1080p）；32 路约 1.4GB，加 RSS 762MB，仍在 6GB 内存内。

### 附：内存观察

- 释放解码器后 RSS 不会立刻回到基线（glibc arena 保留已释放内存），容量规划请按
  **HWM（峰值 RSS）** 估算；长期一个进程内固定开 N 路不会持续增长（bm 反复 open/close 无 fd 泄漏）。
- 设备内存不属于进程 RSS，需单独看 ion heap：VPU heap ≈ 36MB/路 + 18MB 底噪（解码帧池），
  NPU heap ≈ 9.3MB/路（bmcv 图像）；实测数据见第 9 节。

## 已知限制

- 软 mjpeg/硬件 jpeg_bm 都要求偶数宽高；CLI 会自动向下取偶。
- bmcv 路径固定 BT.601 色彩矩阵（与现有 swscale 默认一致）；若需 BT.709 需改代码。
- bmcv 的零拷贝 `bm_image_attach` 在本机 libsophon 0.5.1 上对 NV12 多平面不可用，
  因此每帧仍有 H2D（NV12 3.1MB）+ D2H（BGR 6.2MB）两次拷贝。
- 多路同时 open 时 bm 库会向 stdout 打印若干行加载信息（无法通过 av_log 抑制）。
- 摄像头侧编码/缓冲延迟可能远大于本机解码延迟，端到端优化需从摄像头/NVR 侧入手。
