# 使用与构建指南

本文档提供依赖、构建、运行环境、CLI、C++ / Python API、部署与测试脚本的详细说明；
项目概览与快速开始见 [README](../README.md)。

## 依赖

- FFmpeg 开发库：`libavcodec` / `libavformat` / `libavutil` / `libswscale`（解复用、软解回退、swscale 与 JPEG 编码）
- CANN / VisionSDK DVPP：`acl/acl.h`、`libacl_dvpp_mpi`、`libascendcl`（VisionSDK VDEC 硬解）
- CMake >= 3.10，GCC（C++14）

Ubuntu 安装 FFmpeg 开发库：

```bash
apt install -y libavcodec-dev libavformat-dev libavutil-dev libswscale-dev
```

## 构建

```bash
bash build.sh            # 默认 cli：ascend_decoder + libvideodec-c++.so
bash build.sh cli        # CLI：ascend_decoder + libvideodec-c++.so
bash build.sh lib        # 只构建共享解码核心：libvideodec-c++.so
bash build.sh py         # Python 模块：py_videodec.so + libvideodec-c++.so（需昇腾容器）
bash build.sh all        # cli + py 都构建
```

构建树（中间文件，统一在 `build/` 下，分 cpp / py 两个子目录）：

- `build/cpp/`：cli / lib 的 CMake 构建树
- `build/py/`：py 模块的 CMake 构建树

产物（统一输出到 `build/` 根目录）：

- `build/ascend_decoder`：CLI 可执行文件
- `build/libvideodec-c++.so`：共享解码核心 `VideoDecoder`（CLI / py 模块 / 外部 C++ 均可链接）
- `build/py_videodec.so`：pybind11 模块（CMake 已去掉 Python ABI 后缀、文件名固定）

外部 C++ 程序链接共享解码核心：

```bash
g++ -std=c++14 -I include -L build your_app.cpp -o your_app \
    -l:libvideodec-c++.so \
    $(pkg-config --cflags --libs libavcodec libavformat libavutil libswscale)
```

> 注意：`ascend_decoder` 与 `py_videodec.so` 均链接 `libvideodec-c++.so`；
> 部署/运行时把 `libvideodec-c++.so` 与可执行文件（或 `py_videodec.so`）放同目录，
> 或将其加入 `LD_LIBRARY_PATH`。

### FFmpeg 依赖

解码核心依赖标准 FFmpeg 开发库（解复用、软解回退、swscale、JPEG 编码），由系统 `pkg-config` 自动查找；
硬解由 VisionSDK DVPP VDEC 提供。py 模块需在昇腾容器中执行 `bash build.sh py`
（CANN 8.3.RC1 环境验证）。

## 运行环境

在仓库根目录执行：

```bash
source scripts/env.sh
```

脚本结合 `ASCEND_TOOLKIT_HOME`（默认 `/usr/local/Ascend/ascend-toolkit/latest`）导出
`LD_LIBRARY_PATH`、`PYTHONPATH`。

等价的完整手工命令（仅保留此处，其余文档引用本脚本）：

```bash
export ASCEND_TOOLKIT_HOME=${ASCEND_TOOLKIT_HOME:-/usr/local/Ascend/ascend-toolkit/latest}
source "$ASCEND_TOOLKIT_HOME/set_env.sh" 2>/dev/null || true            # 若 toolkit 提供
source "$ASCEND_TOOLKIT_HOME/../set_env.sh" 2>/dev/null || true
export LD_LIBRARY_PATH="$ASCEND_TOOLKIT_HOME/lib64:$ASCEND_TOOLKIT_HOME/runtime/lib64:$PWD/build:${LD_LIBRARY_PATH:-}"
export PYTHONPATH="$PWD/build:$PWD:${PYTHONPATH:-}"
```

- `LD_LIBRARY_PATH` 需含产物目录与昇腾运行库（`libascendcl`、`libacl_dvpp_mpi`），否则缺依赖
  会导致 VisionSDK 硬解打不开、回退软解（见 [TROUBLESHOOTING.md](TROUBLESHOOTING.md) 1.1）。
- `PYTHONPATH` 需含模块所在目录（如 `build/`）。
- 解码器选择环境变量 `PY_VIDEODEC_DECODER`：`auto`（默认，硬解优先、失败回退软解）/
  `hw`（强制硬解）/ `sw`（强制软解）。

## CLI

产物在 `build/` 下。可先 `cd build` 后执行，或保留相对路径 `./build/ascend_decoder`；运行时实时打印解码耗时统计（累计耗时、平均每帧 ms、解码速率 fps）：

```bash
# 解码本地文件，每秒存 1 张到默认目录 captures/
./build/ascend_decoder -i video.mp4

# RTSP 流，2 秒一张存到 shots/
./build/ascend_decoder -i rtsp://ip:8554/live -o shots -f 2

# 只存前 10 帧（每帧都存）
./build/ascend_decoder -i video.mp4 -f 0 -n 10

# 强制昇腾硬解 + 详细日志
./build/ascend_decoder -i video.mp4 --hw -v

# 双卡环境选 device 1 强制硬解
./build/ascend_decoder -i rtsp://ip:8554/live --hw --device-id 1

# 强制软件解码
./build/ascend_decoder -i video.mp4 --sw

# 稀疏解码：每个关键帧后额外解 5 个 P 帧（降低 VDEC 负载；见 ARCHITECTURE.md）
./build/ascend_decoder -i rtsp://ip:8554/live --hw --decode-mode 2 --sparse-tail 5

# 只解关键帧（等价 --decode-mode 2 --sparse-tail 0）
./build/ascend_decoder -i video.mp4 --hw --keyframe-only

# 手动指定 JPEG 质量（1-31，越小越清晰）与 UDP 传输
./build/ascend_decoder -i rtsp://ip:8554/live -q 3 -t udp

# 硬解 VDEC 直接缩放到 720p（宽 16/高 2 对齐，范围 128..4096）
./build/ascend_decoder -i video.mp4 --hw --resize 1280x720 -f 0 -n 10

# 低频取帧：硬解在 D2H 前只保留约 2fps 帧（其余仍参与解码/参考链）
./build/ascend_decoder -i video.mp4 --hw --decode-fps 2 -f 0

# 设备侧 JPEGE：只回传压缩 JPEG 字节（默认仍走 host NV12 + FFmpeg MJPEG）
./build/ascend_decoder -i video.mp4 --hw --device-jpeg --jpeg-quality 90 -f 0 -n 10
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
| `--hw` | 强制昇腾硬解（找不到则报错退出） | 关闭 |
| `--sw` | 强制软件解码 | 关闭 |
| `--device-id <id>` | 昇腾解码设备号（多卡时选 0/1/...，解码器所在设备） | `0` |
| `--resize <WxH>` | 可选输出尺寸（宽 16/高 2 对齐，128..4096）；硬解由 VDEC resize，软解由 swscale | 原尺寸 |
| `--decode-fps <fps>` | 硬解在 D2H 前只保留约 fps 帧（`<=0`=全部）；低频取帧降回传 | `0` |
| `--device-jpeg` | 设备侧 JPEGE 直接编码 JPEG，只回传压缩字节（需硬解；失败回退） | 关闭 |
| `--jpeg-quality <1-99>` | 设备侧 JPEG 质量，越大越清晰（仅 `--device-jpeg`） | `90` |
| `--decode-mode <0\|1\|2>` | 解码帧型：`0` 全解 / `1` 仅 I/P（软解生效）/ `2` 稀疏（关键帧+tail） | `-1`（全解） |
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
详见 `include/decoder.h`。

### 设备侧帧回调（零拷贝推理接口）

硬解路径可通过 `set_device_frame_callback()` 在 VDEC worker 线程直接拿到设备侧 NV12 地址，
跳过整帧 D2H；`read_frame()` 仍返回元数据帧用于驱动解码循环：

```cpp
VideoDecoder dec;
dec.set_device_frame_callback([](const DeviceFrameView& v) {
    // v.y_plane / v.uv_plane 为设备地址，仅在回调期间有效；
    // 可在此调用 ACL / MindSpore / VisionSDK 消费设备帧。
});
if (!dec.open("rtsp://...")) return 1;
while (dec.read_frame() == 1) {
    const AVFrame* f = dec.frame();   // format=AV_PIX_FMT_NONE、data[0]=nullptr，仅元数据
    av_frame_unref(dec.frame());
}
```

- 回调须在 `open()` 前设置；在 worker 线程执行（ACL context 已设置），不得阻塞或保存
  `DeviceFrameView` 指针；回调抛异常会记一次 `get_error` 并丢弃该帧。
- 软解回退时不生效（`device_frame_callback_active()==false`），行为为原 host NV12 路径；
  与 `set_device_jpeg()` 同时设置时回调优先。
- 回调模式下日志 summary `device_callback=true`、`d2h_bytes=0`（无整帧 D2H）。

## Python 模块

`src/py_ascend_decoder_bind.cpp` 用 pybind11 把同一套昇腾硬解逻辑封装成 `py_videodec` 模块，
**沿用旧模块名 `py_videodec`、API 兼容**，可直接替换（如 `/app/ascend/cpp-libs/py_videodec.so`）：

```python
import py_videodec

decoder = py_videodec.RtspDecoder(
    url, decoder_type=0, timeout_reconnect=50, target_fps=1.0,
    only_key_frame=0, device_id=0, output_width=0, output_height=0,
    channel_id=-1,          # -1=自动分配空闲 VDEC 通道；同一 device 多路也可显式给 0..N-1
    decode_mode=-1,         # -1=全解；2=稀疏（关键帧+tail，降低 VDEC 负载）
    sparse_tail=-1)         # decode_mode=2 时每关键帧后额外解 P 帧数（-1=按 target 自动）
frame = decoder.decode_frame()   # 返回“最新帧”BGR numpy (H,W,3)；空帧返回 None
decoder.release()
```

- 确保 `PYTHONPATH` 含 `build/`（`py_videodec.so` 所在目录），且 `libvideodec-c++.so` 与它同目录
  或可被 `LD_LIBRARY_PATH` 找到。
- 环境变量 `PY_VIDEODEC_DECODER=auto|hw|sw` 选择软硬解（默认 `auto`）。
- `target_fps>0` 且走硬解时，解码核心在 D2H 前按 `target_fps` 选帧
  （`need_display=HI_FALSE` 不搬运），软解仍由后台 worker 限速；`target_fps=0` 输出全部帧。
- `output_width/output_height` 满足 VDEC 对齐（宽 16/高 2、128..4096）时由 VDEC 硬件 resize
  直接输出目标尺寸，否则退回原分辨率 + swscale，输出 BGR 尺寸不变。
- 多路硬解 `channel_id`、稀疏解码、重连语义详见 [ARCHITECTURE.md](ARCHITECTURE.md)。

### 部署

把 `py_videodec.so` 与 **`libvideodec-c++.so`（必须同目录）**
一起拷贝到目标机 `PYTHONPATH` 目录（如 `/app/ascend/cpp-libs/`）覆盖线上 `py_videodec.so`，
确认 `LD_LIBRARY_PATH` 包含昇腾运行库后重启业务即可。`decoder.py` 无需改动。

实测 / 长期观察（60 路软解，`test/stress_decode.py`）：

- 容器内 60 路软解 150s：60/60 出帧、0 错误、126 次重建，RSS 稳定在 350~385MB
  （60 路软解 + 60 线程稳态占用），重建循环不产生额外增长；单路反复构造/释放
  50~60 次 RSS 仅 +0.5~2MB。盒子硬解场景占用通常更低。
- 长时间观察：RSS 有 ~0.2MB/s 级轻微上漂，属 glibc malloc arena 缓存，非逐帧
  泄漏；建议盒子上跑 2h soak 观察是否收敛。

## 环境变量

| 变量 | 说明 | 默认 |
|------|------|------|
| `PY_VIDEODEC_DECODER` | 解码器选择：`auto`（硬解优先、失败回退软解）/ `hw`（强制硬解）/ `sw`（强制软解） | `auto` |
| `PY_VIDEODEC_VERBOSE` | `1` 或 `true` 时打印解码器信息（stderr） | 关闭 |
| `PY_VIDEODEC_DECODE_MODE` | 解码帧型 `all`/`ip`/`i`（或 `0`/`1`/`2`），等价 `decode_mode` | 未设（全解） |
| `PY_VIDEODEC_WORKER_FPS` | 后台转 BGR/送槽限速（`target_fps=0` 时生效） | 未设 |
| `PY_VIDEODEC_D2H_PINNED` | `0`/`false`/`off` 时关闭 pinned host buffer，回退 pageable D2H（对比/排障） | 开启 |
| `PY_VIDEODEC_PINNED_POOL_MB` | pinned host buffer 池上限（MB，`0`=不复用）；默认 64MB 限制多路常驻内存 | `64` |
| `PY_VIDEODEC_VDEC_RESIZE` | `0` 时禁用 VDEC 硬件 resize，仅用 swscale | 开启 |
| `PY_VIDEODEC_OPENCV` | `0`/`false`/`off` 关闭 `py_videodec` 的 OpenCV NV12→BGR 快路径，回退 swscale（仅编译时找到 OpenCV 时有效） | 开启 |
| `PY_VIDEODEC_OPENCV_THREADS` | OpenCV 转换线程数（`>0`；默认 `1`，避免多路/多进程过订阅） | `1` |

> 说明：环境变量名沿用旧 `PY_VIDEODEC_*`，保持不变。
> 诊断日志环境变量 `ASCEND_DEC_LOG*` 见 [DIAGNOSTICS.md](DIAGNOSTICS.md)。现场启动可直接使用 [`scripts/start_nofar_with_decoder_log.sh`](../scripts/start_nofar_with_decoder_log.sh)。

### Nofar 打包产物启动（含解码诊断）

```bash
# 在仓库根目录执行；默认查找 ./dist/nofar-ai-box*.bin
NOFAR_BIN=/absolute/path/to/nofar-ai-box.bin \
  bash scripts/start_nofar_with_decoder_log.sh

# 默认输出：/data/seu/out/logs/dec.jsonl 和 /data/seu/out/logs/log_all
# 验证进程实际产生了 JSONL summary：
grep -c '"kind":"summary"' /data/seu/out/logs/dec.jsonl
```

脚本使用仓库实际支持的 `ASCEND_DEC_LOG*` 变量。若部署目录不同，可覆盖
`LOG_DIR`、`DEC_LOG_FILE`、`APP_LOG_FILE`；日志文件采用追加写，启动前不会清空历史记录。

## 测试 / 压测脚本（test/）

以下命令均在仓库根目录执行。

**`test/stress_decode.py` — 多路压测 + 断流注入**

```bash
# 盒子真实多路（每行一个 openUrl）
python3 test/stress_decode.py --urls-file url.txt --streams 60 \
    --runtime 600 --inject-every 30 --decoder auto --device-id 0

# 本地单路多并发（配合 mediamtx + rtsp_pusher）
python3 test/stress_decode.py --url rtsp://127.0.0.1:8554/live3 \
    --streams 60 --target-fps 2 --runtime 150 --inject-every 20 --decoder sw
```

- `--inject-every N`：每 N 秒强制重建一部分解码器（`--inject-ratio` 比例）模拟断流；
  网络级断流可配合重启 mediamtx / 掐摄像头触发内部带退避重连。
- 输出：每路出帧数、错误数、重建数、全程 RSS（含峰值/增长）。
- 长期观察：长时间 RSS 有 ~0.2MB/s 级轻微上漂，属 glibc malloc arena 缓存，非逐帧
  泄漏；建议盒子上跑 2h soak 观察是否收敛。

**`test/repro_py_videodec_ascend.py` — 现场复现 / 出帧验证**（用本模块直接打流，验证
openUrl PLAY 500 是否复现、画面是否真实出帧，可存 JPEG 核对）：

```bash
# 直连一个 RTSP，持续 60s 并每 5s 存一帧核对真实出图
python3 test/repro_py_videodec_ascend.py --url rtsp://ip:554/openUrl/xxxx \
    --duration 60 --save-dir /tmp/shots --save-interval 5
# 或串行测 url.txt 前 N 个（--count 10 --device-id 0）；其余参数见脚本 docstring
```

**`test/probe_hw_concurrency.py` — 硬解通道容量探针**（并发/常驻测试、channel_id 验证）：

> 定位：用于硬解通道 / `channel_id` 并发验证；容量 / 延迟 / 内存 / 设备利用率综合测量用
> 下方 `probe_ascend_capacity.py`。

```bash
# 阶梯保持：开一条保一条（不释放）逐路加到上限；每卡每路自动分配递增 channel_id
python3 test/probe_hw_concurrency.py --index-file url.txt --devices 0,1 \
    --ladder --batch 1 --rounds 24 --batch-gap 3

# 创建即释放模式看瞬时吞吐：--streams 40 --devices 0,1（可用 --stagger-ms 错峰启动）
```

> 实测结论（310P3）：同一 device 每路显式分配递增 `channel_id` 后，48 路（24/device）
> 同时常驻硬解、0 回退、每路 ~21-27fps 实时（未探到上限）。

**`test/probe_ascend_capacity.py` — 容量 / 延迟 / 内存 / 码流信息探针**：

> 定位：用于容量 / 延迟 / 内存 / 设备利用率综合测量；硬解通道 / `channel_id` 并发验证用
> 上方 `probe_hw_concurrency.py`。`--urls` 默认读 `temp/rtsp_url`，文件不存在会报错退出。

> 注意：探针脚本默认 `decode_mode=2`（稀疏取帧）测量；现场生产参数为 `decode_mode=0`
> （全解），对比/复测请显式传 `--decode-mode 0`（见 [TEST_REPORT.md](TEST_REPORT.md) 5.2）。

```bash
# 1) 逐路码流信息：编码/分辨率/帧率/pix_fmt/GOP/码率（ffprobe）
python3 test/probe_ascend_capacity.py info --urls url.txt

# 2) 端到端延迟（OSD OCR，需 cv2 + rapidocr_onnxruntime；--no-ocr 只测首帧/解码耗时）
python3 test/probe_ascend_capacity.py latency --url "rtsp://..." --saves 20 --device-id 0

# 3) 并发容量阶梯：自动按 device 分配递增 channel_id，并在每级结束采样 DVPP VDEC 利用率
python3 test/probe_ascend_capacity.py capacity --url "rtsp://..." \
    --channels 1,2,4,8,16 --duration 20 --target-fps 1 --device-id 0
python3 test/probe_ascend_capacity.py capacity --urls url.txt \
    --channels 8,16,24 --devices 0,1 --duration 20 --target-fps 2

# 4) 对已有截图目录补做 OSD 延迟分析
python3 test/probe_ascend_capacity.py latency-frames --dir /tmp/latency_shots
```

- 报每级：开流成功/失败数、硬解数、每路交付 fps（均/min/max）、达标路数、开流耗时、
  RSS/HWM/每路内存、fd/线程/CPU；加 `--no-npu` 可关闭 `npu-smi` 采样。
- 设备利用率：脚本用 `npu-smi info -m` 把 CANN `device_id` 映射到 `(NPU ID, Chip ID)`，
  再读 `DVPP VDEC Usage Rate(%)`（AICore 不反映 VDEC 负载）。
- 容量判读：开流数 = N 且硬解数 = N 且每路 fps ≥ `--min-fps` 为稳定级；出现软解回退/
  创建失败/fps 明显低于目标即到拐点。

**`test/decoder_utils.py` — 批量开流工具**：`open_many()` 并行构造解码器（构造期释放 GIL），
默认 `channel_id="auto"` 按 device 分组从 0 递增分配，`device_id` 支持传列表做多 device 轮询。

**`test/capacity_modes.py` — fps 定值下三档 `decode_mode` 容量测试**：统计每 device 硬解/软解
分布，支持 `--channel-base` 规避泄漏通道；示例见脚本 docstring 与 [TEST_REPORT.md](TEST_REPORT.md)。

**`test/test_decoder_smoke.py` — 解码核心样本冒烟测试**（pytest）：用 `build/ascend_decoder`
对给定 mp4 跑全解（`--sw` 与默认 auto），断言保存帧数与 `ffprobe -count_frames` 一致；
未设 `SAMPLE_MP4` 时 skip：

```bash
SAMPLE_MP4=/path/sample.mp4 python3 -m pytest test/test_decoder_smoke.py -q
```

**`test/test_channel_release.py` — 同 channel 创建/释放回归**（pytest）：同 device 默认 channel 与固定
`channel_id=5` 各顺序创建/释放 20 次，校验 `release()` 耗时与出帧；未设 `SAMPLE_MP4` 或未走硬解时 skip：

```bash
SAMPLE_MP4=/path/sample.mp4 python3 -m pytest test/test_channel_release.py -q
```

**`test/test_device_callback.py` — 设备侧帧回调 / 零整帧 D2H 回归**（pytest）：编译运行
`test/test_device_callback.cpp`，校验硬解回调帧数、元数据帧与日志 `d2h_bytes=0`/`device_callback=true`；
未设 `SAMPLE_MP4` 或未走硬解时 skip：

```bash
SAMPLE_MP4=/path/sample.mp4 python3 -m pytest test/test_device_callback.py -q
```

**`test/bench_vision_sdk_throughput.py` — VisionSDK VDEC 吞吐基准**（多设备同步窗口、D2H 带宽、
resize、pinned 对比、D2H 前限频/设备 JPEG）：

```bash
source scripts/env.sh
# 64 路、0/1 双芯、1080p、5s 同步窗口
python3 test/bench_vision_sdk_throughput.py \
    --input temp/test_1080p25_30s.mp4 --devices 0,1 --parallel 64 --window 5
# 硬件 resize 到 720p；页面回退对比；JSON 汇总
python3 test/bench_vision_sdk_throughput.py --input temp/test_1080p25_30s.mp4 \
    --devices 0,1 --parallel 16 --window 3 --resize 1280x720 --json
python3 test/bench_vision_sdk_throughput.py --input temp/test_1080p25_30s.mp4 \
    --devices 0,1 --parallel 64 --window 5 --no-pinned
# 低频取帧（全解样本返回 ~60 帧/750 帧）；设备侧 JPEG
python3 test/bench_vision_sdk_throughput.py --input temp/test_1080p25_30s.mp4 \
    --devices 0 --parallel 1 --window 0 --loops 1 --display-fps 2 --json
python3 test/bench_vision_sdk_throughput.py --input temp/test_1080p25_30s.mp4 \
    --devices 0,1 --parallel 16 --window 3 --device-jpeg --jpeg-quality 90 --json
```

**`test/probe_vdec_channels.py` — 轻量 VDEC 通道上限/泄漏探针**（不建流，统计每芯片成功创建
通道数与 EXIST/SYS_NOT_READY 残留通道）：

```bash
python3 test/probe_vdec_channels.py --devices 0,1 --channels 256 --json
```
