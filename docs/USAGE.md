# 使用与构建指南

本文档提供依赖、构建、运行环境、CLI、C++ / Python API、部署与测试脚本的详细说明；
项目概览与快速开始见 [README](../README.md)。

## 依赖

- FFmpeg 开发库：`libavcodec` / `libavformat` / `libavutil` / `libswscale`
- NVIDIA 驱动（运行时）：`libcuda.so.1`、`libnvcuvid.so.1`，以及 RTX GPU
- CMake >= 3.10，GCC（C++14）
- 硬解需 FFmpeg 带 NVDEC/CUVID 支持（`h264_cuvid` / `hevc_cuvid` 等解码器）

仅系统 FFmpeg/软解构建时，Ubuntu 安装：

```bash
apt install -y libavcodec-dev libavformat-dev libavutil-dev libswscale-dev
```

但系统包通常不含 RTSP 或 CUVID 所需完整能力，硬解请用下方 FFmpeg-NVIDIA。

## 构建

```bash
bash build.sh            # 默认 cli：nvidia_decoder + libvideodec-c++.so
bash build.sh cli        # CLI：nvidia_decoder + libvideodec-c++.so
bash build.sh lib        # 只构建共享解码核心：libvideodec-c++.so
bash build.sh py         # Python 模块：py_videodec.so + libvideodec-c++.so
bash build.sh all        # cli + py 都构建
```

构建树（中间文件，统一在 `build/` 下，分 cpp / py 两个子目录）：

- `build/cpp/`：cli / lib 的 CMake 构建树
- `build/py/`：py 模块的 CMake 构建树

产物（统一输出到 `build/` 根目录）：

- `build/nvidia_decoder`：CLI 可执行文件
- `build/libvideodec-c++.so`：共享解码核心 `VideoDecoder`（CLI / py 模块 / 外部 C++ 均可链接）
- `build/py_videodec.so`：pybind11 模块（CMake 已去掉 Python ABI 后缀、文件名固定）

py 模块额外依赖：`python3-dev`、`python3-numpy`、`pybind11`（含 `pybind11_DIR`）。

外部 C++ 程序链接共享解码核心：

```bash
g++ -std=c++14 -I include -L build your_app.cpp -o your_app \
    -l:libvideodec-c++.so \
    $(pkg-config --cflags --libs libavcodec libavformat libavutil libswscale)
```

> 注意：`nvidia_decoder` 与 `py_videodec.so` 均链接 `libvideodec-c++.so`；
> 部署/运行时把 `libvideodec-c++.so` 与可执行文件（或 `py_videodec.so`）放同目录，
> 或将其加入 `LD_LIBRARY_PATH`。

### FFmpeg-NVIDIA 编译

硬解需 FFmpeg 带 `h264_cuvid` / `hevc_cuvid` 等 CUVID 解码器。仓库脚本会编译安装
nv-codec-headers 与 FFmpeg 6.0：

```bash
bash ffmpeg/ffmpeg_build.nvidia.sh                           # 产物：temp/ffmpeg/build/ffmpeg-nvidia/
bash ffmpeg/ffmpeg_build.nvidia.sh --sample /tmp/test.h264  # 可选：硬解冒烟
NV_CODEC_HEADERS_TAG=n12.0.16.0 bash ffmpeg/ffmpeg_build.nvidia.sh  # 老驱动可换低版本头
```

脚本默认使用 nv-codec-headers `n12.2.72.0`（需驱动 >= 对应 CUDA 版本；旧驱动可通过
环境变量调整）；编译本身不需要 CUDA Toolkit，运行时由 FFmpeg 动态加载 NVIDIA 驱动库。

`build.sh` 会自动按顺序查找 FFmpeg：`NVIDIA_FFMPEG_PREFIX` → `/app/ffmpeg-nvidia` →
`temp/ffmpeg/build/ffmpeg-nvidia`；都找不到时 `cli/lib` 回退系统 FFmpeg、`py` 报错。
也可手动指定：

```bash
export PKG_CONFIG_PATH="$PWD/temp/ffmpeg/build/ffmpeg-nvidia/lib/pkgconfig"
bash build.sh cli
NVIDIA_FFMPEG_PREFIX="$PWD/temp/ffmpeg/build/ffmpeg-nvidia" bash build.sh py
```

容器内若已有 `/app/ffmpeg-nvidia`，无需重编。

## 运行环境

- `LD_LIBRARY_PATH` 需含 FFmpeg-NVIDIA 的 lib（如 `temp/ffmpeg/build/ffmpeg-nvidia/lib`
  或 `/app/ffmpeg-nvidia/lib`）。
- `PYTHONPATH` 需含模块所在目录（如 `build/`）。
- NVIDIA 驱动与 GPU 可用：`nvidia-smi`、`libcuda.so.1`、`libnvcuvid.so.1`。
- 解码器选择环境变量 `PY_VIDEODEC_DECODER`：`auto`（默认，硬解优先、失败回退软解）/
  `hw`（强制硬解）/ `sw`（强制软解）。

示例：

```bash
export NVIDIA_FFMPEG_PREFIX="$PWD/temp/ffmpeg/build/ffmpeg-nvidia"
export LD_LIBRARY_PATH="$NVIDIA_FFMPEG_PREFIX/lib:${LD_LIBRARY_PATH:-}"
export PYTHONPATH="$PWD/build:${PYTHONPATH:-}"
```

验证硬解可用：

```bash
"$NVIDIA_FFMPEG_PREFIX/bin/ffmpeg" -hide_banner -decoders | grep -E 'h264_cuvid|hevc_cuvid'
```

## CLI

产物在 `build/` 下。可先 `cd build` 后执行，或保留相对路径 `./build/nvidia_decoder`；运行时实时打印解码耗时统计（累计耗时、平均每帧 ms、解码速率 fps）：

```bash
# 解码本地文件，每秒存 1 张到默认目录 captures/
./build/nvidia_decoder -i video.mp4

# RTSP 流，2 秒一张存到 shots/
./build/nvidia_decoder -i rtsp://ip:8554/live -o shots -f 2

# 只存前 10 帧（每帧都存）
./build/nvidia_decoder -i video.mp4 -f 0 -n 10

# 强制 NVIDIA 硬解 + 详细日志
./build/nvidia_decoder -i video.mp4 --hw -v

# 多卡环境选 GPU 1 强制硬解
./build/nvidia_decoder -i rtsp://ip:8554/live --hw --device-id 1

# 强制软件解码
./build/nvidia_decoder -i video.mp4 --sw

# 稀疏解码：每个关键帧后额外解 5 个 P 帧（降低 NVDEC 负载；见 ARCHITECTURE.md）
./build/nvidia_decoder -i rtsp://ip:8554/live --hw --decode-mode 2 --sparse-tail 5

# 只解关键帧（等价 --decode-mode 2 --sparse-tail 0）
./build/nvidia_decoder -i video.mp4 --hw --keyframe-only

# 手动指定 JPEG 质量（1-31，越小越清晰）与 UDP 传输
./build/nvidia_decoder -i rtsp://ip:8554/live -q 3 -t udp
```

### 命令行参数

| 参数 | 说明 | 默认值 |
|------|------|--------|
| `-i <input>` | 输入：本地视频文件 或 `rtsp://` 地址 | 必填 |
| `-o <dir>` | 图片保存目录（自动创建） | `captures` |
| `-f <sec>` | 保存间隔（秒），`0` = 每帧保存 | `1` |
| `-n <count>` | 最多保存张数，`0` = 不限 | `0` |
| `-q <1-31>` | JPEG 质量，越小越清晰 | `2` |
| `-t <tcp\|udp>` | RTSP 传输协议 | `tcp` |
| `--hw` | 强制 NVIDIA 硬解（找不到/打不开则报错退出） | 关闭 |
| `--sw` | 强制软件解码 | 关闭 |
| `--device-id <id>` | NVIDIA GPU 序号（`nvidia-smi` 中的 GPU index） | `0` |
| `--decode-mode <0\|1\|2>` | 解码帧型：`0` 全解 / `1` 仅 I/P / `2` 稀疏（关键帧+tail） | `-1`（全解） |
| `--sparse-tail <n>` | `decode-mode=2` 时每关键帧后额外解 n 个 P 帧（`-1`=按 target 自动） | `-1` |
| `--keyframe-only` | 只解关键帧（等价 `--decode-mode 2 --sparse-tail 0`） | 关闭 |
| `-v` | 显示解码器等详细信息 | 关闭 |
| `-h, --help` | 显示帮助 | — |

### 图片命名

按保存时刻生成文件名（含毫秒与序号，避免重名）：

```text
captures/20260901_143523_012_0000.jpg
         └─ 年 月 日 时 分 秒 毫秒 序号
```

## C++ 共享库

头文件在 `include/`，链接 `libvideodec-c++.so`（运行时置于可执行文件同目录或加入 `LD_LIBRARY_PATH`）：

```cpp
#include "decoder.h"
#include <cstdio>

int main(int argc, char** argv) {
    VideoDecoder dec;
    dec.set_transport("tcp");
    dec.set_decoder_choice(DecoderChoice::Auto);   // Auto / Hw / Sw
    dec.set_device_id(0);                          // NVIDIA GPU 序号
    if (argc < 2 || !dec.open(argv[1])) {          // 本地文件 或 rtsp://
        fprintf(stderr, "open failed\n");
        return 1;
    }
    int r;
    while ((r = dec.read_frame()) == 1) {          // 1=有帧，0=断流/EOF
        const AVFrame* f = dec.frame();
        const uint8_t* bgr = nullptr;
        int ls = 0, w = 0, h = 0;
        if (dec.convert(f, AV_PIX_FMT_BGR24, 0, 0, &bgr, &ls, &w, &h)) {
            // ... 使用 BGR 数据 ...
        }
        av_frame_unref(dec.frame());
    }
    dec.close();
    return 0;
}
```

```bash
# 编译并运行
g++ -std=c++14 -I include main.cpp -o app -L build -l:libvideodec-c++.so \
    $(pkg-config --cflags --libs libavcodec libavformat libavutil libswscale)
./app rtsp://ip:8554/live
```

主要接口：`open()` / `read_frame()` / `frame()` / `convert()` / `reconnect()` / `close()`，
详见 `include/decoder.h`。`set_device_id()` 用于多 GPU 选择；`set_channel_id()` 仅为旧
旧 API 兼容保留，NVIDIA 后端忽略。

## Python 模块

`src/py_nvidia_decoder_bind.cpp` 用 pybind11 把同一套 NVIDIA 硬解逻辑封装成 `py_videodec` 模块，
**沿用旧模块名 `py_videodec`、API 兼容**，可直接替换：

```python
import py_videodec

decoder = py_videodec.RtspDecoder(
    url, decoder_type=0, timeout_reconnect=50, target_fps=1.0,
    only_key_frame=0, device_id=0, output_width=0, output_height=0,
    channel_id=-1,          # 保留参数；NVIDIA NVDEC 忽略
    decode_mode=-1,         # -1=全解；2=稀疏（关键帧+tail，降低 NVDEC 负载）
    sparse_tail=-1)         # decode_mode=2 时每关键帧后额外解 P 帧数（-1=按 target 自动）
frame = decoder.decode_frame()   # 返回“最新帧”BGR numpy (H,W,3)；空帧返回 None
decoder.release()
```

- `device_id` 为 NVIDIA GPU 序号（对应 CUVID `gpu` 选项，与 `nvidia-smi` 的 index 一致）。
- 确保 `PYTHONPATH` 含 `build/`（`py_videodec.so` 所在目录），且 `libvideodec-c++.so` 与它同目录
  或可被 `LD_LIBRARY_PATH` 找到。
- 环境变量 `PY_VIDEODEC_DECODER=auto|hw|sw` 选择软硬解（默认 `auto`）。
- 稀疏解码、重连语义详见 [ARCHITECTURE.md](ARCHITECTURE.md)。
- `used_hw()`/`decoder_name()` 反映当前解码会话的硬解/解码器；流结束（EOF/释放）后复位，
  如需记录请在解码期间或首帧返回后读取（详见 `TEST_REPORT.md` §5.2）。

### 部署

把 `py_videodec.so` 与 **`libvideodec-c++.so`（必须同目录）**
一起拷贝到目标机 `PYTHONPATH` 目录覆盖线上 `py_videodec.so`，
确认 `LD_LIBRARY_PATH` 包含 FFmpeg-NVIDIA 的 lib、目标机有 NVIDIA 驱动后重启业务即可。
`decoder.py` 无需改动。

## 环境变量

| 变量 | 说明 | 默认 |
|------|------|------|
| `PY_VIDEODEC_DECODER` | 解码器选择：`auto`（硬解优先、失败回退软解）/ `hw`（强制硬解）/ `sw`（强制软解） | `auto` |
| `PY_VIDEODEC_VERBOSE` | `1` 或 `true` 时打印解码器信息（stderr） | 关闭 |
| `PY_VIDEODEC_DECODE_MODE` | 解码帧型 `all`/`ip`/`i`（或 `0`/`1`/`2`），等价 `decode_mode` | 未设（全解） |
| `PY_VIDEODEC_WORKER_FPS` | 后台转 BGR/送槽限速（`target_fps=0` 时生效） | 未设 |
| `NVIDIA_FFMPEG_PREFIX` | 构建时指定带 nvdec/cuvid 的 FFmpeg 前缀 | 未设 |
| `CUDA_VISIBLE_DEVICES` | 标准 NVIDIA 环境变量，可限制进程可见 GPU | 未设 |

> 说明：环境变量名沿用旧 `PY_VIDEODEC_*`，保持不变。
> 诊断日志环境变量 `NVIDIA_DEC_LOG*` 见 [DIAGNOSTICS.md](DIAGNOSTICS.md)。

## 测试 / 压测脚本（test/）

以下命令均在仓库根目录执行。

**`test/stress_decode.py` — 多路压测 + 断流注入**

```bash
# 真实多路（每行一个 openUrl）
python3 test/stress_decode.py --urls-file url.txt --streams 60 \
    --runtime 600 --inject-every 30 --decoder auto --device-id 0

# 本地单路多并发（配合 mediamtx + rtsp_pusher）
python3 test/stress_decode.py --url rtsp://127.0.0.1:8554/live3 \
    --streams 60 --target-fps 2 --runtime 150 --inject-every 20 --decoder sw
```

- `--inject-every N`：每 N 秒强制重建一部分解码器（`--inject-ratio` 比例）模拟断流；
  网络级断流可配合重启 mediamtx / 掐摄像头触发内部带退避重连。
- 输出：每路出帧数、错误数、重建数、全程 RSS（含峰值/增长）。

**`test/repro_py_videodec_nvidia.py` — 现场复现 / 出帧验证**（用本模块直接打流，验证
openUrl PLAY 500 是否复现、画面是否真实出帧，可存 JPEG 核对）：

```bash
# 直连一个 RTSP，持续 60s 并每 5s 存一帧核对真实出图
python3 test/repro_py_videodec_nvidia.py --url rtsp://ip:554/openUrl/xxxx \
    --duration 60 --save-dir /tmp/shots --save-interval 5
# 或串行测 url.txt 前 N 个（--count 10 --device-id 0）；其余参数见脚本 docstring
```

**`test/probe_hw_concurrency.py` — NVDEC 硬解上限探针**（并发/常驻测试）：

```bash
# 阶梯保持：开一条保一条（不释放）逐路加到上限
python3 test/probe_hw_concurrency.py --index-file url.txt --devices 0,1 \
    --ladder --batch 1 --rounds 24 --batch-gap 3

# 创建即释放模式看瞬时吞吐：--streams 40 --devices 0,1（可用 --stagger-ms 错峰启动）
```

**`test/probe_nvidia_capacity.py` — 容量 / 延迟 / 内存 / 码流信息探针**：

```bash
# 1) 逐路码流信息：编码/分辨率/帧率/pix_fmt/GOP/码率（ffprobe）
python3 test/probe_nvidia_capacity.py info --urls url.txt

# 2) 端到端延迟（OSD OCR，需 cv2 + rapidocr_onnxruntime；--no-ocr 只测首帧/解码耗时）
python3 test/probe_nvidia_capacity.py latency --url "rtsp://..." --saves 20 --device-id 0

# 3) 并发容量阶梯：设备利用率由 nvidia-smi 采样
python3 test/probe_nvidia_capacity.py capacity --url "rtsp://..." \
    --channels 1,2,4,8,16 --duration 20 --target-fps 1 --device-id 0
python3 test/probe_nvidia_capacity.py capacity --urls url.txt \
    --channels 8,16,24 --devices 0,1 --duration 20 --target-fps 2

# 4) 对已有截图目录补做 OSD 延迟分析
python3 test/probe_nvidia_capacity.py latency-frames --dir /tmp/latency_shots
```

- 报每级：开流成功/失败数、硬解数、每路交付 fps（均/min/max）、达标路数、开流耗时、
  RSS/HWM/每路内存、fd/线程/CPU；加 `--no-npu` / `--no-gpu` 可关闭 `nvidia-smi` 采样。
- 设备利用率：脚本用 `nvidia-smi --query-gpu=...` 采样 `utilization.gpu`、
  `utilization.decoder`（NVDEC）与显存（旧驱动不支持 decoder 字段时自动降级）。
- 容量判读：开流数 = N 且硬解数 = N 且每路 fps ≥ `--min-fps` 为稳定级；出现软解回退/
  打开失败/fps 明显低于目标即到拐点。

**`test/bench_single_decode.py` — 单路解码能力/优化基准**：对比硬解/软解、`target_fps`
限速与 `decode_mode=2` 稀疏，输出 JSON（打开耗时/首帧/发布帧率/CPU/RSS/GPU 采样）：

```bash
# 单路全解硬解 / 软解 / target_fps=2 / 稀疏（--urls + --index 或直接 --url）
python3 test/bench_single_decode.py --urls temp/rtsp_urls --index 0 \
    --duration 10 --target-fps 0 --decode-mode 0 --decoder hw
python3 test/bench_single_decode.py --urls temp/rtsp_urls --index 0 \
    --duration 10 --target-fps 2 --decode-mode 2 --sparse-tail -1 --decoder hw
```

**`test/decoder_utils.py` — 批量开流工具**：`open_many()` 并行构造解码器（构造期释放 GIL），
`device_id` 支持传列表做多 GPU 轮询；`channel_id` 仅为旧 API 兼容保留。

**`test/capacity_modes.py` — fps 定值下三档 `decode_mode` 容量测试**：统计每 GPU 硬解/软解
分布；示例见脚本 docstring 与 [TEST_REPORT.md](TEST_REPORT.md)。
