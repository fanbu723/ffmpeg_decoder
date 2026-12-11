# jetson_decoder — Jetson nvmpi 硬解码取帧工具

基于 FFmpeg 的取帧工具，使用 **Jetson nvmpi 硬件解码器**（`h264_nvmpi` / `hevc_nvmpi`，
底层 NVDEC + VIC）解码本地视频或 RTSP 流，输出三种产物：

- **CLI**：`jetson_decoder`，命令行取帧并保存 JPEG
- **共享库**：`libjetson_decoder.so`（`VideoDecoder` 核心，供 C++ 程序直接链接）
- **Python 模块**：`py_jetson_decoder`，兼容旧 `py_videodec` 的 `RtspDecoder` API

本分支基于 `dev`，与昇腾版本功能一致，差异只在硬件解码后端与构建链接的 FFmpeg：

| 项目 | 昇腾版 | jetson-ffmpeg（本分支） |
|------|--------|--------------------------|
| 硬解解码器 | `h264_ascend` / `h265_ascend` | `h264_nvmpi` / `hevc_nvmpi`（以及 mpeg4/mpeg2/vp8/vp9 nvmpi） |
| FFmpeg | 昇腾定制 FFmpeg | `ffmpeg_nvmpi_aarch64`（FFmpeg 6.0） |
| 解码输出像素格式 | 通常 NV12 | `YUV420P` |
| RTSP 超时选项 | `stimeout`（旧版本） | `timeout`（FFmpeg 6.0） |
| `device_id` / `channel_id` | 有效 | 保留 API，nvmpi 单设备忽略 |
| `decode_mode`（skip_frame） | 硬解生效 | `0/1` 硬解不生效；`2` 在**解复用层**丢非关键包，硬/软解都生效 |

## 功能特性

- 优先 nvmpi 硬解，找不到对应解码器时自动回退软解
- 支持本地视频文件与 RTSP 流（`rtsp://` / `rtsps://`），断流自动重连（带退避）
- CLI 按保存时刻命名图片：`YYYYMMDD_HHMMSS_mmm_seq.jpg`
- JPEG 输出用 FFmpeg 内置 `mjpeg` 编码器，无第三方依赖
- py 模块后台线程持续消费流（socket 不积压），`decode_frame()` 返回**最新一帧**（BGR numpy）
- `only_key_frame` 用“关键包后的第一帧”标记过滤（兼容 nvmpi 异步取帧、不设置 AVFrame 关键帧标志）
- **关键帧锚定稀疏解码**（`decode_mode=2` / CLI `--key-only`）：解复用层全速读包但只把
  关键帧（+可选 `--sparse-tail N` 个 P 帧）送进解码器，低频取帧时解码量降到约 1/GOP，
  同时 socket 不积压、延迟不随并发/时长爬升
- 可选 RTSP 传输协议、JPEG 质量、保存间隔/张数、输出分辨率

## 依赖

- **FFmpeg**：`ffmpeg_nvmpi_aarch64`（FFmpeg 6.0 + nvmpi 解码器）
  默认优先使用本仓库自编版本 `temp/ffmpeg/build/ffmpeg-nvmpi`
  （由 `ffmpeg/ffmpeg_build.jetson.sh` 生成，产物在 `temp/ffmpeg/build/`，`include/` + `lib/`），
  其次旧预编译包 `/home/nvidia/dongfan/nfr-alg-rt/3rdlibs/arm/ffmpeg_nvmpi_aarch64`
  （`include/` + `new-libs/`）。两种库目录布局都支持。
- Jetson Multimedia API 运行库（`libnvbufsurface`、`libnvjpeg`、V4L2 NVDEC 等，
  位于 `/usr/lib/aarch64-linux-gnu/nvidia`）
- CMake >= 3.10，GCC（C++14）
- py 模块额外需要：`python3-dev`、`python3-numpy`、`pybind11-dev`（或 `pip install pybind11`）

可用 `FFMPEG_ROOT` 环境变量或 `-DFFMPEG_ROOT=...` 覆盖 FFmpeg 路径。
构建产物带 `rpath` 指向 `${FFMPEG_ROOT}` 的库目录与 `$ORIGIN`，运行时无需额外配置即可加载。

## 构建

镜像由仓库根 `Dockerfile` 构建（编译工具、FFmpeg 依赖、pybind11/numpy 都由 apt
装好，不需要每次进容器装）：

```bash
docker compose build                                          # ubuntu:22.04 + Python 3.10
BASE_IMAGE=ubuntu:24.04 PY_VERSION=3.12 docker compose build  # ubuntu:24.04 + Python 3.12
APT_MIRROR=http://mirrors.tuna.tsinghua.edu.cn/ubuntu-ports docker compose build
                                                              # 附加：apt 换源
docker compose up -d          # 启动容器，项目挂载到 /work
```

Python 版本由基础镜像决定（3.10 用 `ubuntu:22.04`，3.12 用 `ubuntu:24.04`，不装
PPA、不用 pip 装解释器）；`PY_VERSION` 只做一致性校验，和基础镜像自带的
`python3` 不一致会直接构建失败。构建出的 `py_jetson_decoder.so` 必须与目标机
运行它的 Python 小版本一致。

Jetson Multimedia API（`/usr/src/jetson_multimedia_api`）与 nvbuf 运行库仍由
compose 从宿主机挂载，镜像里不带；FFmpeg 本身由 `ffmpeg/ffmpeg_build.jetson.sh`
在容器内编译。

在容器内构建（项目挂载在 `/work`）：

```bash
docker exec -it ffmpeg_decoder bash
docker exec ffmpeg_decoder bash -lc 'cd /work && bash build.sh all'
```

构建命令：
```bash
bash build.sh           # 默认 cli
bash build.sh cli       # CLI：build/jetson_decoder + build/libjetson_decoder.so
bash build.sh lib       # 只构建共享库：build/libjetson_decoder.so
bash build.sh py        # Python 模块：build/py_jetson_decoder.so + 共享库
bash build.sh all       # cli + py

# 指定 FFmpeg：
FFMPEG_ROOT=/path/to/ffmpeg_nvmpi_aarch64 bash build.sh all
```

构建树在 `build/cpp`、`build/py`，最终产物统一输出到 `build/`。

## 快速开始

```bash
# CLI：本地文件，每秒存 1 张到 captures/
./build/jetson_decoder -i video.mp4

# CLI：RTSP 流，强制 nvmpi 硬解
./build/jetson_decoder -i rtsp://127.0.0.1:8554/live --hw -v

# Python 模块
export PYTHONPATH="$PWD/build:$PYTHONPATH"
python3 - <<'PY'
import py_jetson_decoder
d = py_jetson_decoder.RtspDecoder("rtsp://127.0.0.1:8554/live", target_fps=1.0)
frame = d.decode_frame()      # numpy uint8 BGR (H,W,3)，空帧 None
print(None if frame is None else frame.shape, d.decoder_name())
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
| `--hw` | 强制 nvmpi 硬解 | 关闭 |
| `--sw` | 强制软解（对比验证用） | 关闭 |
| `--device-id` | 保留参数（nvmpi 单设备，忽略） | `0` |
| `--key-only` | 只解关键帧（解复用层丢弃非关键包） | 关闭 |
| `--sparse-tail` | 稀疏模式下每个关键帧后额外解的 P 帧数 | `0` |
| `-v, --verbose` | 显示解码器等详细信息 | 关闭 |
| `-h, --help` | 显示帮助 | — |

> CLI 的 `-f` 用的是**保存时刻（wall clock）**，不是视频时间轴。本地视频全速解码时，
> 短片可能很快解完，`-f 1` 只会存 1 张；RTSP 场景下才接近“每 N 秒一张”。

## Python 模块：py_jetson_decoder

```python
import py_jetson_decoder

decoder = py_jetson_decoder.RtspDecoder(
    url,
    decoder_type=0,
    timeout_reconnect=50,
    target_fps=1.0,        # 后台转 BGR/送槽限速；0 = 不限速
    only_key_frame=0,      # 1 = 只返回关键帧（仍会解码非关键帧）
    device_id=0,           # 保留参数，nvmpi 忽略
    output_width=0,        # 0 = 源宽度
    output_height=0,       # 0 = 源高度
    channel_id=-1,         # 保留参数，nvmpi 忽略
    decode_mode=-1,        # 0=全解 1=仅I/P 2=仅关键帧(解复用层丢包，硬解也生效)
    sparse_tail=-1,        # decode_mode=2 时：-1=自动(按 target_fps×GOP 算)，>=0=手动指定
)
frame = decoder.decode_frame()   # numpy uint8 BGR (H,W,3)；空帧 None；重连耗尽抛 RuntimeError
decoder.release()
```

实现要点：

- 构造函数内释放 GIL，几十路并发构造不会在 GIL 上串行排队。
- 后台线程持续 `read_frame` 全速消费，socket 不积压；`decode_frame()` 返回最新帧槽。
- 默认 `target_fps` 只限制“转 BGR/送槽”频率，不减少解码量。
- `decode_mode=2`（仅关键帧）时解码核心已按关键帧限流，后台不再叠加转换限速
 （否则会把“隔一个关键帧才转”量化成交付率腰斩）。
- `only_key_frame=1` 用解码核心维护的“关键包后的第一帧”标记过滤（nvmpi 异步取帧，
  且 `AVFrame` 不带关键帧标志；标记只由关键包置位，不会被后续非关键包清除）。
- RTSP 打开时**不设置 `allowed_media_types`**（默认建全部轨），避免海康 openUrl 网关
  在 PLAY 阶段返回 500（详见 `docs/rtsp_play500/README.md`）。

### 部署

把 `py_jetson_decoder.so` 与 `libjetson_decoder.so` 一起拷贝到目标机同一目录
（如某个 PYTHONPATH 目录），确认能加载 `${FFMPEG_ROOT}` 下的库与 Jetson multimedia
库后重启业务即可。模块已去掉 Python ABI 后缀，文件名固定为 `py_jetson_decoder.so`。

### 解码模式（decode_mode）说明

`decode_mode` 选择解码帧型：

| 值 | 语义 | nvmpi 硬解 | 软解回退 |
|----|------|------------|----------|
| 0 / `all` | 全解 I/P/B | 全解 | 全解 |
| 1 / `ip` | 跳过非参考帧(B) | 仍全解（nvmpi 未实现 skip_frame） | 生效 |
| 2 / `i` | 只解关键帧(I) | **解复用层丢弃非关键包**（真正省解码） | 生效 |

`decode_mode=2` 是实现要点：解复用仍然全速读取并丢弃包（socket 不积压），只把
关键帧（及其后若干 P 帧）送进解码器。不同摄像头 GOP 不同（本仓库实测有
0.4s/1.0s/2.0s/4.0s 多档），只解关键帧在很多源上不够 2fps，所以默认采用
**自动 tail**：运行时用关键包 PTS 间隔测出该流 GOP，再按 target_fps 计算每 GOP
保留帧数 `N = ceil(target_fps × GOP) + 1`（末位 +1 为余量，抵消源端丢包/抖动）。

用法（**免填**，推荐）：`RtspDecoder(url, target_fps=2, decode_mode=2)`，
`sparse_tail` 默认 `-1` 即自动；想强制手动再传 `sparse_tail=N`。
对应环境变量 `PY_VIDEODEC_SPARSE_TAIL=N`（一旦设置会覆盖自动值）、
CLI `--sparse-tail N`。

> 注意：`only_key_frame=1` 与 `decode_mode=2` 不同。前者仍在全量解码后才过滤输出，
> 后者直接减少送进解码器的包。低频取帧场景应使用 `decode_mode=2`。

## 环境变量

| 变量 | 说明 |
|------|------|
| `PY_VIDEODEC_DECODER` | `auto`（默认）/ `hw`（强制硬解）/ `sw`（强制软解） |
| `PY_VIDEODEC_VERBOSE` | `1`/`true` 打印解码器与分辨率 |
| `PY_VIDEODEC_DECODE_MODE` | `all`/`ip`/`i` 或 `0`/`1`/`2`（默认全解；`2`=稀疏只解关键帧） |
| `PY_VIDEODEC_SKIP_B` | `1` 等价 `ip`（旧开关） |
| `PY_VIDEODEC_SPARSE_TAIL` | `decode_mode=2` 时每个关键帧后额外解的 P 帧数（默认 `0`） |
| `PY_VIDEODEC_WORKER_FPS` | `target_fps=0` 时后台转 BGR 的自定义限速 |
| `JETSON_DEC_REBUILD_SEC` | 周期性重建 nvmpi 解码器的间隔（秒，默认 `60`，`<=0` 关闭） |

### 周期性重建解码器（JETSON_DEC_REBUILD_SEC）

nvmpi/NVDEC 在**单次硬解会话内**会缓慢累积 NvBuffer / dma-buf 与 `/dev/nvdec` 句柄，
这部分内存不体现在普通堆统计里，光靠析构回收不掉；症状是多路 7x24 运行后
整机可用内存缓慢下降，停/重连越多掉得越快（与参考项目
`videocodec/utils_jetson/MEMORY_LEAK_FIX.md` 的结论一致）。

本库的做法：按 `JETSON_DEC_REBUILD_SEC` 间隔，在**关键帧上**释放并重建解码器
（保留 RTSP 连接与解复用状态），把累积封顶。重建瞬间解码器里在途的少量帧会丢失
（实时码率下通常 1~2 帧），换来内存长期平稳。设 `0` 可关闭。

## 性能 / 容量参考（实测）

测试环境：Jetson（6 核容器）、源为 `1920×1080 HEVC 25fps`（关键帧每 0.4s，GOP=10），
目标 2fps 取帧。

| 模式 | 并发 | 结果 |
|------|------|------|
| 全解 `decode_mode=0` | 9 路 | 稳定，p95 ≤0.36s |
| 全解 `decode_mode=0` | 10 路 | 解不动：2 分钟内延迟涨到 8~9s（全量解码吞吐不足） |
| 稀疏 `decode_mode=2` | 24 路 | **10 分钟稳定：p50 −0.38~0.22s，p95 460~763ms，max ≤1.1s，无漂移** |
| 稀疏 `decode_mode=2` | 28 路 | 30s 窗口达标：p95 752ms，每路 3.5fps |
| 稀疏 `decode_mode=2` | **30 路** | **30s 窗口达标：p95 400ms，每路 3.57fps（min 3.40）** |
| 稀疏 `decode_mode=2` | 32 路 | 延迟 ~4.9s（复测两次均不达标）→ **超出上限** |

结论：低频（2fps）取帧务必用 `decode_mode=2`，解码量从“全帧率”降到“关键帧率”，
同一台机器 2fps 并发从 9 路提升到 **30 路**（延迟 p95 0.4~0.75s，远低于 3s）。
生产建议留余量用 **≤28 路**（24 路已做 10 分钟长稳验证）。

稀疏模式上限受**内存/CPU**共同约束（实测约 150MB/路）：30 路时可用内存约 1.1GB，
32 路时降到 ~0.8GB 并出现延迟悬崖。nvmpi 每个解码器固定分配 32 个 1080p 输出缓冲
（源码 `MAX_BUFFERS`，约 100MB/路）是主要内存开销；若需更高并发，可评估降低
`MAX_BUFFERS`（需用远端同版本 nvmpi 源码重编 libnvmpi）或使用子码流/`resize`。

## 测试 / 压测（test/）

```bash
# 单路 RTSP 码流指纹诊断（新客户流第一件事）：codec/profile/pix_fmt/分辨率/fps/
# 关键帧间隔(GOP秒+GOP帧)/B帧占比/真实帧率/是否硬解/单路延迟/建议配置
python3 test/python/probe_stream_profile.py "rtsp://user:pass@host:port/path"
python3 test/python/probe_stream_profile.py "URL" --json          # 机器可读
python3 test/python/probe_stream_profile.py "URL" --no-ocr        # 不测水印延迟

# 60 路并发 + 断流注入
python3 test/python/stress_decode.py --url rtsp://127.0.0.1:8554/live3 \
    --streams 60 --target-fps 2 --runtime 150 --inject-every 20 --decoder auto

# “N 路 + 固定 2fps” 容量阶梯（解码量按关键帧稀疏，输出每级硬解数与实际交付帧率）
python3 test/python/probe_fps_capacity.py \
    --url rtsp://192.168.6.20:8556/nfr265/0002 \
    --levels 16,24,32 --target-fps 2 --decode-mode 2 --warmup 12 --measure 12 --stop-on-fail

# 容量+延迟阶梯（推荐：低频取帧用稀疏模式，同时看 fps 与端到端延迟）
python3 test/python/probe_capacity_latency.py \
    --urls rtsp://.../0000,rtsp://.../0001,rtsp://.../0002 \
    --levels 16,24,32 --target-fps 2 --decode-mode 2 --latency-max-ms 3000

# 现场复现 / 出帧验证
python3 test/python/repro_py_videodec_jetson.py --url rtsp://ip:554/openUrl/xxxx

# 并发硬解上限探针
python3 test/python/probe_hw_concurrency.py --url rtsp://ip:554/openUrl/xxxx --streams 8

# 统计流的 I/P/B 帧占比（根治 “为什么有 B 帧/是否有 B 帧” 的疑问）
# 编译：见 test/cpp/bframe_ratio.cpp 头部注释
/tmp/bframe_ratio rtsp://ip:554/Streaming/Channels/1401 15 tcp

# 只解复用（不解码）：测包到达速率 / 码率，区分“源端帧率不足”与“本机解码跟不上”
/tmp/bframe_ratio rtsp://ip:554/Streaming/Channels/1401 15 tcp --no-decode
```

## 对照：全量解码模式（decode_mode=0，旧数据）

> 以下数据是**全量硬解**（每一帧都解码）下只按“交付帧率”判定的结果，
> 并不代表低延迟：`target_fps` 只限输出，交付的帧可能是积压的旧帧。
> 低频取帧请改用上文 `decode_mode=2`（稀疏），延迟结论见本节末尾。

环境：Orin NX 16G（8 核，1×NVDEC），容器 `ffmpeg_decoder`，源流
`rtsp://192.168.6.20:8556/nfr265/0002`（**HEVC 1920×1080@25fps**），
`target_fps=2`，逐级常驻加压（
`test/python/probe_fps_capacity.py --levels 4,...,40 --stop-on-fail`）：

| 并发 | 硬解 | 实际交付 | 开流后可用内存 | 备注 |
|------|------|----------|----------------|------|
| 8   | 8/8   | 2.0 fps | ~3.7 GB | 稳 |
| 16  | 16/16 | ~1.9 fps | ~2.2 GB | 稳 |
| 24  | 24/24 | ~1.8 fps | ~1.3 GB | 稳 |
| 32  | 32/32 | ~1.75 fps | ~0.37 GB | **技术上限**（全硬解、交付达标，但内存已很紧）|
| 36  | 36/36 | 0.33~0.66 fps | ~0.28 GB | 越过拐点：NVDEC 吞吐不足，源端出现 RTP cseq 告警 |

说明：

- 这里每一路都是**全量硬解**（源 25fps 全部解码），`target_fps` 只限制“转 BGR/送槽”，
  所以 2fps 场景不会降低 VDEC 负载。
- 拐点由两个因素共同决定：**NVDEC 吞吐**（≈800 fps@1080p，32×25=800 已打满；
  36×25=900 超出就会掉帧）与**内存**（nvmpi 每路固定分配帧池 + capture buffer，
  1080p 约 60~100MB/路）。降分辨率（如 720p）或空闲机器可再多开。
- 测试用的是同一个 URL，36 路时源端开始报 `RTP: PT=60: bad cseq`，真实多摄像头
  场景每路一个源，网络侧压力另计；本机解码侧上限不变。
- 探针带 `--min-free-mb` 保护，避免把整机内存吃穿。

### 延迟约束（全量解码，2fps 取帧，水印法）

`target_fps=2` 
**不降低解码负载**（仍然是全量硬解），所以并发上限由“实时解码吞吐”决定，而不是内存。
用两路探针（`test/python/probe_latency_watermark.py` 读右上角毫秒水印，
`test/python/probe_capacity_latency.py` 做容量+延迟阶梯）在 JP6 Orin NX 8G 上实测：

| 并发 | 硬解 | 延迟 p50 | 延迟 p95 | 备注 |
|---|---|---|---|---|
| 8 | 8/8 | ≈0 | ≤0.22s | 30s 窗口 |
| 9 | 9/9 | ≈-0.1s | ≤0.36s | **10 分钟稳定，漂移噪声级** |
| 10 | 10/10 | 8~9s 且持续增长 | — | 超出解码吞吐 |

原因：全速取帧实测，8 路每路 25.8fps（共 ~206fps），10 路每路只剩 17.6fps
（共 ~176fps）——本机 HEVC 1080p **硬解总吞吐约 200~225fps**。
9×25=225 恰好在边缘，10×25=250 明显超出，TCP/解复用积压导致延迟无界增长。

> 注意：水印钟与本机存在约 -0.1~-0.2s 的固定偏差，表中 p50 出现负值属正常；
> 关键是看 p95 与漂移。若需要留 10% 余量，生产建议 ≤8 路。

**改用 `decode_mode=2`（稀疏只解关键帧）后**，同样的 2fps 与延迟口径下可稳定跑到
**30 路**（30s 窗口 p95 400ms，24 路已做 10 分钟长稳 p95 ≤0.76s），详见前文
“性能 / 容量参考（实测）”。

## 图片命名

```text
captures/20260901_143523_012_0000.jpg
         └─ 年 月 日 时 分 秒 毫秒 序号
```

## 工作原理

1. 打开输入，找到视频流，按编码类型选择 `h264_nvmpi` / `hevc_nvmpi` 等硬解，失败回退软解
2. `VideoDecoder::read_frame()` 读包 → 解码 → 返回一帧（nvmpi 输出 `YUV420P`）
3. CLI：按保存间隔选帧，`swscale` 转 JPEG 像素格式后用内置 `mjpeg` 编码器写文件
4. py：后台线程持续解码，`convert` 转 BGR24 放入最新帧槽；`decode_frame()` 取最新帧
5. RTSP 断流自动重连（带退避；预算耗尽抛 `RuntimeError` 或退出）
6. 本地文件到尾：先等待解码管线排空，再送 flush 包取尽尾帧
7. 按 `JETSON_DEC_REBUILD_SEC` 周期性重建硬解解码器（只在关键帧上，回收 dma-buf/fd）
8. `Ctrl+C` 安全退出并打印统计

### 实现要点与坑

- **不要给解复用器设 `AVFMT_FLAG_NOBUFFER`**：实测（JetPack 6 + 2024 版 nvmpi）会在解到
  40+ 帧后让 NvMMLite 的 capture 线程报 `VideoErrorInfo_NullFrameBuffer` 并停止出帧，
  后续包被静默丢弃。本仓库已移除该标志。
- **nvmpi 是异步、非阻塞取帧**（内部 capture 线程 + 帧池），所以文件尾会丢极少量帧：
  10s/30fps 测试片 300 帧可解 296，30 帧短片可解 22（`ffmpeg` CLI 同样转速下只有 5）。
- **读包/收帧循环**先排空解码器已就绪的帧再读下一包，避免发送被逼到 `EAGAIN`
  后丢包堆积（旧实现会一直丢包直到读失败）。
- **numpy 首次导入死锁**：pybind11 的 numpy 接口是懒初始化，多路并发构造时若首次
  import numpy 发生在后台线程，CPython 导入锁 + GIL 会死锁（线程全卡在
  `numpy/core/multiarray.py` 导入链，主线程也拿不到 GIL）。模块在
  `PYBIND11_MODULE` 里预加载 numpy 规避。
- **关键帧标志**：FFmpeg 6.0 的 `AVFrame` 只有 `key_frame`，没有 `AV_FRAME_FLAG_KEY`
  （6.1 才加），且 nvmpi 不设置它；`only_key_frame` 统一用解码核心维护的
  “关键包后的第一帧”标志（软/硬解通用）。该标志**只由关键包置位，不因后续
  非关键包清零**：nvmpi 送完关键包后往往先返回 `EAGAIN`，若按“最近送包”
  更新，会把尚未吐出的关键帧误标成非关键帧（`only_key_frame=1` 时一直取不到帧）。

> 解码始终是“全量解码 + 选择性输出”：H.264/H.265 的 P/B 帧依赖前序参考帧，
> 无法只解码目标帧。具体见上文 `decode_mode` 说明。

## 项目结构

```text
ffmpeg_decoder/
├── include/
│   └── decoder.h                          # 共享库公共 API
├── src/
│   ├── core/
│   │   └── decoder.cpp                    # 共享解码核心 -> libjetson_decoder.so
│   ├── cli/
│   │   └── jetson_decoder.cpp             # 命令行取帧 -> jetson_decoder
│   └── python/
│       ├── py_jetson_decoder_bind.cpp     # pybind11 模块 -> py_jetson_decoder.so
│       └── py_jetson_decoder_bind.hpp     # 模块内部声明（仅 python/ 使用）
├── test/
│   ├── python/                            # 压测 / 复现 / 硬解探针
│   └── cpp/
│       └── bframe_ratio.cpp               # I/P/B 帧占比统计工具
├── ffmpeg/
│   └── ffmpeg_build.jetson.sh             # 自编 FFmpeg+nvmpi（产物在 temp/ffmpeg/build/）
├── Dockerfile                             # 构建/运行镜像（工具链与依赖已内置）
├── .dockerignore                          # 镜像构建上下文排除项
├── CMakeLists.txt                         # 三个产物：core / CLI / py 模块
├── build.sh                               # 构建入口
├── docker-compose.yaml                    # 构建/运行容器
└── README.md
```

## 验证记录

2026-12 在容器 `ffmpeg_decoder` 内（JP6 / Orin，链接仓库自编的
`temp/ffmpeg/build/ffmpeg-nvmpi`）实测：

- 构建：`bash build.sh cli` / `bash build.sh py` 均一次通过（py 需 `python3-dev`、
  `python3-numpy`、`pybind11-dev`）。
- CLI：1080p H.264 测试片 `--hw` 调用 `h264_nvmpi` 解码并输出 JPEG；
  完整文件解码 296/300 帧（与 `ffmpeg` CLI 一致，尾帧受 nvmpi 异步取帧限制）；
  30 帧短片解码 22 帧（`ffmpeg` CLI 仅 5 帧，本实现的排空+flush 已明显优于它）。
- 周期性重建：`JETSON_DEC_REBUILD_SEC=0.2` 连续重建十几轮，解码持续可用、不崩溃。
- `only_key_frame=1` 与高频重建（`0.2s`）组合下持续取帧正常（异步取帧导致的
  关键帧漏标已修复）。
- `py_jetson_decoder`：`hw` 模式解码本地 H.264，`decode_frame()` 返回
  `(H,W,3) uint8` BGR；持续 2.5s 解码 225 帧；`release()` 正常释放。
