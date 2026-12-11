# sophon_decoder — Sophon（BM1684X）VPU 硬解取帧工具

基于 FFmpeg 的取帧/解码工具，使用 **Sophon VPU 硬件解码器**（`h264_bm` / `hevc_bm`，
底层 BM1684X VPU + libsophon），解码本地视频或 RTSP 流，输出三种产物：

- **CLI**：`sophon_decoder`，命令行取帧并保存 JPEG（优先硬件 JPEG `jpeg_bm`）
- **共享库**：`libsophon_decoder.so`（`VideoDecoder` 核心，供 C++ 程序直接链接）
- **Python 模块**：`py_sophon_decoder`，兼容旧 `py_videodec` 的 `RtspDecoder` API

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
bash build.sh cli       # CLI：build/sophon_decoder + build/libsophon_decoder.so
bash build.sh lib       # 只构建共享库：build/libsophon_decoder.so
bash build.sh py        # Python 模块：build/py_sophon_decoder.so + 共享库
bash build.sh all       # cli + py

# 指定 FFmpeg / pybind11（若 pybind11 装在自定义路径）：
FFMPEG_ROOT=/opt/sophon/sophon-ffmpeg-latest \
PYTHONPATH=/path/to/pybind11-prefix \
bash build.sh all
```

构建树在 `build/cpp`、`build/py`，最终产物统一输出到 `build/`。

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
import py_sophon_decoder
d = py_sophon_decoder.RtspDecoder("rtsp://127.0.0.1:8554/live", target_fps=1.0,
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

## Python 模块：py_sophon_decoder

```python
import py_sophon_decoder

decoder = py_sophon_decoder.RtspDecoder(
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
- 稀疏模式（`decode_mode=2`）下后台不再叠加转换限速，按关键帧(+tail)交付。
- 关键帧过滤依赖解码核心的 `last_packet_key()`（bm 走 `pict_type==I`）。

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
| 消费端要每路 25fps BGR | `decode_mode=0` + `target_fps=0` | swscale CPU 受限，建议降输出分辨率 |

### 附：内存观察

- 释放解码器后 RSS 不会立刻回到基线（glibc arena 保留已释放内存），容量规划请按
  **HWM（峰值 RSS）** 估算；长期一个进程内固定开 N 路不会持续增长（bm 反复 open/close 无 fd 泄漏）。
- 设备 TPU 内存（`bm-smi` 的 Memory-Usage）与 VPU 解码无关，不在此统计范围内。

## 已知限制

- 软 mjpeg/硬件 jpeg_bm 都要求偶数宽高；CLI 会自动向下取偶。
- 多路同时 open 时 bm 库会向 stdout 打印若干行加载信息（无法通过 av_log 抑制）。
- 摄像头侧编码/缓冲延迟可能远大于本机解码延迟，端到端优化需从摄像头/NVR 侧入手。
