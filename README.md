# ascend_decoder — 昇腾硬解码取帧工具

基于 FFmpeg 的取帧工具：使用**昇腾硬件解码器**（`h264_ascend` / `h265_ascend`）解码本地视频或 RTSP 流，把画面保存为 JPEG 图片，并**按保存时刻命名**。

提供三种产物：**CLI**（`ascend_decoder` 命令行取帧）、**共享库**（`libvideodec-c++.so`，供 C++ 程序链接）、
**Python 模块**（`py_videodec.so`，沿用旧模块名，`RtspDecoder` API 兼容）。

> 优化建议、已完成项与后续规划见
> [`docs/OPTIMIZATION.md`](docs/OPTIMIZATION.md)；故障排查见
> [`docs/TROUBLESHOOTING.md`](docs/TROUBLESHOOTING.md)；容量/实时性测试数据见
> [`docs/TEST_REPORT.md`](docs/TEST_REPORT.md)。

## 功能特性

- 优先使用昇腾硬件解码（H.264 → `h264_ascend`，H.265 → `h265_ascend`），无硬解时自动回退软解
- 支持本地视频文件与 RTSP 流（`rtsp://`），RTSP 断线自动重连
- 图片按保存时刻命名：`YYYYMMDD_HHMMSS_mmm_seq.jpg`
- JPEG 输出用 FFmpeg 内置 `mjpeg` 编码器，无第三方依赖
- 低延迟拉流：RTSP 解复用开启 `AVFMT_FLAG_NOBUFFER`，解码器开启 `AV_CODEC_FLAG_LOW_DELAY`
- 实时显示解码耗时统计：累计解码耗时、平均每帧耗时（ms）、解码速率（fps）
- 可选保存间隔、张数上限、JPEG 质量、RTSP 传输协议

## 依赖

- FFmpeg 开发库：`libavcodec` / `libavformat` / `libavutil` / `libswscale`
- CMake >= 3.10，GCC（C++14）
- 昇腾硬解需 FFmpeg 已编译昇腾支持（含 `h264_ascend` / `h265_ascend` 解码器）

Ubuntu 安装 FFmpeg 开发库（仅系统 FFmpeg/软解构建；硬解需下方 FFmpeg-Ascend）：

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
- `build/py_videodec.so`：pybind11 模块（与 `libvideodec-c++.so` 同在 build/）

外部 C++ 程序链接共享解码核心：

```bash
g++ -std=c++14 -I include -L build your_app.cpp -o your_app \
    -l:libvideodec-c++.so \
    $(pkg-config --cflags --libs libavcodec libavformat libavutil libswscale)
```

> 注意：`ascend_decoder` 与 `py_videodec.so` 均链接 `libvideodec-c++.so`，
> 部署/运行时应让该库与可执行文件同目录（程序已带 `$ORIGIN` RPATH），
> 或将其加入 `LD_LIBRARY_PATH`。

### 昇腾 FFmpeg（FFmpeg-Ascend）编译

硬解需 FFmpeg 带 `h264_ascend` / `h265_ascend`。可用仓库脚本从官方来源（Ascend/VisionSDK）编译：

```bash
bash ffmpeg/ffmpeg_build.ascend.sh                           # 产物：temp/ffmpeg/build/ffmpeg-ascend/
bash ffmpeg/ffmpeg_build.ascend.sh --sample /tmp/test.h264  # 可选：硬解冒烟
```

`build.sh` 会自动按顺序查找 FFmpeg：`ASCEND_FFMPEG_PREFIX` → `/app/ffmpeg-ascend` →
`temp/ffmpeg/build/ffmpeg-ascend`；都找不到时 `cli/lib` 回退系统 FFmpeg、`py` 报错。
也可手动指定：

```bash
export PKG_CONFIG_PATH="$PWD/temp/ffmpeg/build/ffmpeg-ascend/lib/pkgconfig"
bash build.sh cli
ASCEND_FFMPEG_PREFIX="$PWD/temp/ffmpeg/build/ffmpeg-ascend" bash build.sh py
```

运行时将 `temp/ffmpeg/build/ffmpeg-ascend/lib` 与昇腾运行库加入 `LD_LIBRARY_PATH`（见「运行依赖」）。
容器内若已有 `/app/ffmpeg-ascend`，无需重编。

## 快速开始

```bash
# 1) 构建（CLI / lib 本机可编；py 模块需昇腾容器）
bash build.sh all

# 2) CLI：解码本地文件，每秒存 1 张到 captures/
./build/ascend_decoder -i video.mp4

# 3) Python 模块（PYTHONPATH 指向 build/，libvideodec-c++.so 同在 build/）
PYTHONPATH=build python3 - <<'PY'
import py_videodec
dec = py_videodec.RtspDecoder("rtsp://ip:8554/live", target_fps=2.0)
frame = dec.decode_frame()          # numpy uint8 BGR (H, W, 3)，空帧返回 None
dec.release()
PY
```

## 使用方式

构建后产物：`./build/ascend_decoder`（CLI）、`./build/libvideodec-c++.so`（共享库）、
`./build/py_videodec.so`（Python 模块）。

### CLI — 命令行工具

产物在 `build/` 下。可先 `cd build` 后执行，或保留相对路径 `./build/ascend_decoder`：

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
```

完整参数见下文「CLI 详解」参数表。

### lib — C++ 共享库

头文件在 `include/`，链接 `libvideodec-c++.so`（运行时与可执行文件同目录，已带 `$ORIGIN` RPATH）：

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
# 运行时 build/libvideodec-c++.so 需在可执行文件同目录，或加入 LD_LIBRARY_PATH
g++ -std=c++14 -I include main.cpp -o app -L build -l:libvideodec-c++.so \
    $(pkg-config --cflags --libs libavcodec libavformat libavutil libswscale)
./app rtsp://ip:8554/live
```

主要接口：`open()` / `read_frame()` / `frame()` / `convert()` / `reconnect()` / `close()`，
详见 `include/decoder.h`。

### py — Python 模块

```python
import py_videodec

dec = py_videodec.RtspDecoder(
    "rtsp://ip:8554/live",              # url
    decoder_type=0, timeout_reconnect=50, target_fps=1.0,
    only_key_frame=0, device_id=0, output_width=0, output_height=0,
    channel_id=0)                        # 同一 device 多路硬解须给互不相同的号（见下）
frame = dec.decode_frame()   # 返回“最新帧”BGR numpy (H,W,3)；空帧返回 None
dec.release()
```

- 确保 `PYTHONPATH` 含 `build/`（`py_videodec.so` 所在目录），且 `libvideodec-c++.so` 与它同目录。
- 环境变量 `PY_VIDEODEC_DECODER=auto|hw|sw` 选择软硬解（默认 `auto`）。
- 模块名沿用旧 `py_videodec`，`RtspDecoder` API 兼容，完整说明见下文 pybind11 模块章节。

### test — 测试 / 压测脚本（test/）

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
python3 test/repro_py_videodec_ascend.py --url rtsp://10.201.1.53:554/openUrl/xxxx \
    --duration 60 --save-dir /tmp/shots --save-interval 5
# 或串行测 url.txt 前 N 个（--count 10 --device-id 0）；其余参数见脚本 docstring
```

**`test/probe_hw_concurrency.py` — 硬解通道容量探针**（并发/常驻测试、channel_id 验证）：

```bash
# 阶梯保持：开一条保一条（不释放）逐路加到上限；每卡每路自动分配递增 channel_id
python3 test/probe_hw_concurrency.py --index-file url.txt --devices 0,1 \
    --ladder --batch 1 --rounds 24 --batch-gap 3

# 创建即释放模式看瞬时吞吐：--streams 40 --devices 0,1（可用 --stagger-ms 错峰启动）
```

> 实测结论（310P3）：同 device 多路硬解必须用不同 channel_id，否则只有第 1 路成功；
> 显式分配后 48 路（24/device）同时常驻硬解、0 回退、每路 ~21-27fps 实时（未探到上限）。

**`test/probe_ascend_capacity.py` — 容量 / 延迟 / 内存 / 码流信息探针**（移植自 sophon 容量探针）：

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

- 报每级：开流成功/失败数、硬解数、每路交付 fps（均/min/max）、达标路数、开流耗时、RSS/HWM/每路内存、fd/线程/CPU；加 `--no-npu` 可关闭 `npu-smi` 采样。
- 设备利用率：脚本用 `npu-smi info -m` 把 CANN `device_id` 映射到 `(NPU ID, Chip ID)`，再读 `DVPP VDEC Usage Rate(%)`（AICore 不反映 VDEC 负载）。
- 容量判读：开流数 = N 且硬解数 = N 且每路 fps ≥ `--min-fps` 为稳定级；出现软解回退/创建失败/fps 明显低于目标即到拐点。

**`test/decoder_utils.py` — 批量开流工具**：`open_many()` 并行构造解码器（构造期释放 GIL），默认 `channel_id="auto"` 按 device 分组从 0 递增分配，`device_id` 支持传列表做多 device 轮询。

## pybind11 模块：py_videodec.so（沿用旧模块名，API 兼容）

`src/py_ascend_decoder_bind.cpp` 用 pybind11 把同一套昇腾硬解逻辑封装成 `py_videodec` 模块，
**沿用旧模块名 `py_videodec`、API 兼容**，可直接替换（如 `/app/ascend/cpp-libs/py_videodec.so`）：

```python
import py_videodec
decoder = py_videodec.RtspDecoder(
    url, decoder_type=0, timeout_reconnect=50, target_fps=1.0,
    only_key_frame=0, device_id=0, output_width=0, output_height=0,
    channel_id=-1,            # -1=插件默认；同一 device 多路硬解需各给 0..N-1
    decode_mode=-1,           # -1=全解；2=稀疏（关键帧+tail，降低 VDEC 负载）
    sparse_tail=-1)           # decode_mode=2 时每关键帧后额外解 P 帧数（-1=按 target 自动）
frame = decoder.decode_frame()   # 返回“最新帧”BGR numpy (H,W,3)；空帧返回 None
decoder.release()
```

**关键修复**：打开 RTSP 时**不设置 `allowed_media_types`**（FFmpeg 默认建全部轨）。
历史版本的 py_videodec 曾限制为 `allowed_media_types=video`，只 SETUP 视频轨，导致海康
openUrl 网关在 PLAY 阶段返回 500（网关要求 SDP 里所有轨都 SETUP 完才放行）。
本实现建双轨，PLAY 即放行。

**多路硬解必须设 `channel_id`（重要，310P3 实测）**：`h264_ascend`/`h265_ascend`
插件若不设 `channel_id`，所有实例默认共用 channel 0 → 同一 device 上第 2 路硬解
`create` 失败（`-1610252284`），表现为“每 device 只能 1 路硬解”。同一 device
并发多路硬解时，务必给每路分配**互不相同**的 `channel_id`（0..N-1；不同 device
各自从 0 起；同一摄像头断流重连/重建时沿用同一编号）。实测（310P3 双 device、
1080p H.264/H.265，全程保持解码）：**48 路同时常驻硬解、每路 ~21-27fps 实时、
0 回退、未到上限**（阶梯保持测试见 `test/probe_hw_concurrency.py --ladder`）。

### 构建（昇腾容器内）

在昇腾容器 `nofar8.3RC1-20260811-df` 中执行（链接 `/app/ffmpeg-ascend`，含昇腾硬解）：

```bash
bash build.sh py
```

产物：`./build/py_videodec.so`（CMake 已去掉 Python ABI 后缀、文件名固定，
便于部署/替换；/data 挂载进容器，可在容器内编译）。

### 运行依赖

- `LD_LIBRARY_PATH` 需含：`/app/ffmpeg-ascend/lib`、昇腾运行库
  （容器内先 `source "$ASCEND_TOOLKIT_HOME/set_env.sh"`）。
- `PYTHONPATH` 需含模块所在目录。
- 解码器选择环境变量 `PY_VIDEODEC_DECODER`：`auto`（默认，硬解优先、失败回退软解）/
  `hw`（强制硬解）/ `sw`（强制软解）。

### 部署

把 `py_videodec.so` 与 **`libvideodec-c++.so`（必须同目录）**
一起拷贝到目标机 PYTHONPATH 目录（如 `/app/ascend/cpp-libs/`）覆盖线上 `py_videodec.so`，
确认 `LD_LIBRARY_PATH` 包含 ffmpeg-ascend 与昇腾运行库后重启业务即可。`decoder.py` 无需改动。

**实测 / 长期观察（60 路软解，`test/stress_decode.py`）**：
- 容器内 60 路软解 150s：60/60 出帧、0 错误、126 次重建，RSS 稳定在 350~385MB
  （60 路软解 + 60 线程稳态占用），重建循环不产生额外增长；单路反复构造/释放
  50~60 次 RSS 仅 +0.5~2MB。盒子硬解场景占用通常更低。
- 长时间观察：RSS 有 ~0.2MB/s 级轻微上漂，属 glibc malloc arena 缓存，非逐帧
  泄漏；建议盒子上跑 2h soak 观察是否收敛。

> 压测用例（命令）见上方「test — 测试 / 压测脚本」小节，此处不复述。

### 多路（~60 路）与断流重连

- **后台解码线程 + 最新帧槽**：每个 `RtspDecoder` 自带一个后台线程，全速
  `read_frame` + 转 BGR，把**最新帧**写入内部槽；`decode_frame()` 返回槽中最新帧
  （等帧时释放 GIL，60 路互不饿死）。后台全速消费使 RTSP socket 不积压，因此
  **低频取帧（如每 0.5s 一帧）拿到的也是实时画面**，不会因“每次只读积压旧帧”
  而滞后 10s+（修复前 mediamtx 会持续报 `reader is too slow`）。
  注意：`decode_frame()` 返回“最新帧”，低频调用会天然去重；若需逐帧处理请提高
  调用频率或按该语义调整上层逻辑。
  `target_fps>0` 时后台转换/发布按**固定到期节拍**限速（`next_due` 每 `1/target_fps`
  步进一次；首帧对齐到期时刻，落后超过一周期则重新对齐，不连发补帧），避免转换
  耗时逐帧叠加把输出间隔推长。
- **断流重连**在后台线程完成：断流后带退避（1s 起、封顶 5s）重连，重连预算由
  `timeout_reconnect` 推导（如 50 → 5 次）；预算耗尽后置 fatal，`decode_frame`
  抛 `RuntimeError`，交由上层 `decoder.py` 指数退避整体重建解码器。
- 已修复的健壮性问题：
  - `avcodec_receive_frame` 得到的帧 `av_frame_unref` 释放引用（否则长跑内存泄漏）；
  - 重连耗尽后 `ifmt_` 为空的空指针崩溃（改为走重连/抛异常）；
  - 无退避的重连风暴；`decode_frame`/`release` 加互斥锁（防并发释放崩溃）；
  - `avformat_network_init/deinit` 多实例引用计数；
  - **构造函数释放 GIL**：RTSP 打开/解码器初始化耗时数秒，若持 GIL，60 路同时构造会
    在 GIL 上串行排队，导致启动极慢甚至主线程饿死。
- 容器内验证（软解路径）：2000 帧解码 RSS 平稳；50~60 次构造/释放 RSS 仅 +0.5~2MB
  （无泄漏）；EOF 优雅返回 `None`；多实例并发无异常。
- 日志：`PY_VIDEODEC_VERBOSE=1` 打印解码器信息；默认 FFmpeg 日志只保留 ERROR，
  避免 60 路重连时刷屏。`PY_VIDEODEC_DECODER=auto|hw|sw` 选择软硬解。

### 解码帧型与稀疏解码（decode_mode / sparse）

昇腾插件 `ascend_dec.c` **不实现 `skip_frame`**，因此单靠 `skip_frame`（`decode_mode=1/2`
原来只设它）对硬解**无效**，VDEC 仍全量解码。为此在**解复用层**新增稀疏解码：

- `decode_mode=2`（或 `--keyframe-only` / py `decode_mode=2`）只放行**关键帧及其后
  `sparse_tail` 个 P 帧**，其余包直接丢弃，真正降低 VDEC 负载（每段仍从关键帧起解，
  参考链完整，不花屏）。`sparse_tail` 显式值即保留帧数；`<0` 时按
  `N=ceil(target_fps×GOP)+1` 自动估算（首个 GOP 先只解关键帧）。
- `decode_mode=1`（仅 I/P，丢 B）仍只设 `skip_frame`，对**软解**生效；硬解插件无法在
  解复用层区分 P/B，故对硬解无效果（保留兼容）。

实测（10s/250 帧、GOP=50 的样本）：全解 250 帧；`sparse_tail=0` 解 5 帧；
`sparse_tail=5` 解 30 帧。

> 权衡：稀疏解码以“少解”换负载，但最新帧的新鲜度受 GOP 影响（tail 越小、丢弃段越长，
> 帧越旧）。低延迟优先的场景请用全解或较大的 `sparse_tail`；纯低频取帧（如 1fps）
> 可用稀疏以大幅降 VDEC 占用。

### 出帧完整性修复

- **EOF flush**：昇腾 VDEC 异步出帧，旧实现在 `av_read_frame` 见 EOF 时直接关流，
  管线里未产出的尾帧全部丢失（曾出现插件“出 49 帧”而应用“解码 0 帧”）。现在 EOF 时
  送 `flush(NULL)` 并逐帧排空到 `AVERROR_EOF`（含 `EAGAIN` 重试）。
- **送包不丢包**：`avcodec_send_packet` 在“已有一帧待取”时会返回 `EAGAIN`，旧实现
  直接丢包（快速读文件时每几十帧丢 1 帧）。现在保留该包，先 `receive` 腾空再重试。
- **本地文件不再设 `AVFMT_FLAG_NOBUFFER`**：该标志会让 mp4 带 B 帧码流按 PTS 而非 DTS
  顺序出包，硬解参考帧错乱大量丢帧（实测 50 帧只出 20 帧）。仅 RTSP 保留（低延迟）。
- **关键帧标记**：插件不设置 `AVFrame.key_frame`，改用解码核心维护的“关键包后的第一帧”
  （`last_packet_key()`），`only_key_frame=1` 才真正可用。

## 诊断日志（默认关闭）

CLI 和 Python 模块共用一套 JSONL 诊断日志（`include/log.hpp` + `src/log.cpp`，解码核心埋点 +
调用方合并输出），默认完全关闭（关闭时 `DecodeTrace` 为 `nullptr`，调用点仅一次判空）：

| 环境变量 | 默认 | 说明 |
|---|---|---|
| `ASCEND_DEC_LOG` | `off` | `off` / `summary`（每秒汇总）/ `frames`（逐帧 JSONL + 每秒 summary） |
| `ASCEND_DEC_LOG_INTERVAL` | `1.0` | summary 周期（秒） |
| `ASCEND_DEC_LOG_SAMPLE` | `1` | frames 模式每 N 帧输出一条（1=每帧） |
| `ASCEND_DEC_LOG_SLOW_MS` | `0` | 慢帧阈值（本地端到端 ms）；>0 时未命中采样也强制输出该帧 |
| `ASCEND_DEC_LOG_FILE` | 空 | 输出文件（追加写），空=stderr；**建议指定文件**避免与普通 stderr 日志交错 |

```bash
ASCEND_DEC_LOG=summary ASCEND_DEC_LOG_FILE=/tmp/dec.jsonl \
  ./build/ascend_decoder -i "rtsp://..." -f 2

# Python 模块同样生效（每 10 帧采一帧，慢于 200ms 必出）
ASCEND_DEC_LOG=frames ASCEND_DEC_LOG_SAMPLE=10 ASCEND_DEC_LOG_SLOW_MS=200 \
  ASCEND_DEC_LOG_FILE=/tmp/dec_frames.jsonl PYTHONPATH=$PWD/build python3 app.py
```

主要字段：

- **帧标识**：`kind=frame`、`inst/pid`、`seq`、`pts/pts_ms`、`type`（I/P/B/S）、`key`、`pkt_size`、`epoch`（流重置/重连计数）。
- **时间与延迟**：`arr_wall_ms`（包到达墙钟）、`demux_wait_ms`、`pkt_iat_ms`、`pkt_delta_ms`、`pkt_jitter_ms`、`send_to_recv_ms`、`decode_call_ms`、`loop_ms`、`conv_ms/conv_path`（昇腾当前为 `sws`/`none`）、`encode_ms/write_ms/save_ms`（CLI）、`local_e2e_ms`、`slot_age_ms`、`consumer_wait_ms`。
- **网络/播放进度**：`pkt_drift_ms`、`dec_drift_ms`、`decoded_media_rate`（直播流用，1.0=跟上实时；绝对偏移无意义，看是否持续增长/小于 1）。
- **挤压与背压**：`inflight/inflight_max`（近似已送包-已收帧，昇腾异步 VDEC 正常约 1~2，以本机稳态为准）、`send_eagain`、`pkt_gap`（>max(2×帧间隔,100ms) 的间隔计数）、`pts_map_miss`、`sparse_dropped`、`pacing_skip`、`pacing_late_reset`（落后超过一个周期后重新对齐到期时刻）、`key_filtered`、各类 `*_fps`、`in`/`drop` 计数。
- **消费端**：`consumer_calls`、`consumer_missed_frames`、`consumer_seq_gap_max`、`slot_age_ms`、`consumer_wait_ms`。
- **上下文**：`src`（已脱敏 `***@`）、`decoder`（如 `h264_ascend`/`h265_ascend`/`h264`）、`hw`、`channel_id`（VDEC 通道号，多路排查用）、`decode_mode`、`target_fps`、`sparse_tail`、`cpu_pct`（进程级）、`gop_ms`、`reconnect`。
- **设备侧利用率不在日志内**：昇腾用 `npu-smi info -t usages -i <NPU ID> -c <Chip ID>` 看 `DVPP VDEC Usage Rate(%)`（注意 `-i` 是 NPU ID 而非 `device_id`，用 `npu-smi info -m` 映射）。`AICore(%)` 不反映 VDEC 解码负载。

判定速查：

1. `demux_wait` 尖峰/明显大于正常帧间隔（实时流正常约等帧间隔，25fps≈40ms）、`pkt_iat` p95/max 大、`pkt_gap` 多；`inflight` 稳定、`send_to_recv` 稳定、`npu-smi` VDEC 利用率空闲 → **网络/源端**。
2. `demux_wait` 低、`dec_drift` 持续增长、`decoded_media_rate < 1`；`inflight` 升高、`send_eagain` 增加、`send_to_recv` 增长；`npu-smi` `DVPP VDEC Usage Rate` 接近 100% → **硬件解码来不及**。
3. `conv_ms/loop_ms` 高、`pacing_skip` 高、CPU 高；`npu-smi` VDEC 利用率不高 → **本地转换/worker 瓶颈**（`inflight` 随后也会升高，别误判成解码慢）。
4. `consumer_seq_gap_max > 1` 持续而 `slot_age_ms` 小 → **消费端慢但最新帧语义已吸收（丢旧帧）**；`slot_age_ms` 高先查 worker 发布频率、`target_fps`、调度/锁，不要直接归因消费端。
5. `decode_mode=2` + `gop_ms`/`slot_age` 呈 GOP 周期、`dec_drift` 稳定 → **稀疏/GOP 固定延迟**。
6. `hw=false` → **回退软解**（看 `decoder` 是否 `h264`/`hevc`；此时 `npu-smi` VDEC 利用率为 0 属正常）。
7. 所有本地指标正常但 OSD 端到端仍高且稳定 → **摄像头/NVR 编码缓冲或 GOP**（需源侧配合；本日志的 `local_e2e_ms` 不包含摄像头→应用前的延迟）。

离线分析：用仓库 skill [`skills/decoder-log-analysis`](skills/decoder-log-analysis/SKILL.md) 与脚本生成报告草稿（仅依赖 Python 3 标准库）：

```bash
python3 skills/decoder-log-analysis/scripts/analyze_decoder_log.py \
  /tmp/dec_frames.jsonl [--app-log /path/app.log] \
  [--focus-inst 0] [--top 10] [--stall-ms 200] -o /tmp/report.md

# 脚本自测
python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py
```

## 环境变量

| 变量 | 说明 | 默认 |
|------|------|------|
| `PY_VIDEODEC_DECODER` | 解码器选择：`auto`（硬解优先、失败回退软解）/ `hw`（强制硬解）/ `sw`（强制软解） | `auto` |
| `PY_VIDEODEC_VERBOSE` | `1` 或 `true` 时打印解码器信息（stderr） | 关闭 |
| `PY_VIDEODEC_DECODE_MODE` | 解码帧型 `all`/`ip`/`i`（或 `0`/`1`/`2`），等价 `decode_mode` | 未设（全解） |
| `PY_VIDEODEC_WORKER_FPS` | 后台转 BGR/送槽限速（`target_fps=0` 时生效） | 未设 |

> 说明：环境变量名沿用旧 `PY_VIDEODEC_*`，保持不变。

## CLI 详解

```bash
# 解码本地文件，每秒保存 1 张到默认目录 captures/
./build/ascend_decoder -i video.mp4

# 解码 RTSP 流，保存到 shots/，间隔 2 秒
./build/ascend_decoder -i rtsp://127.0.0.1:8554/live3 -o shots -f 2

# 保存前 10 帧（每帧都存）
./build/ascend_decoder -i video.mp4 -f 0 -n 10

# 强制昇腾硬解（找不到硬解则报错退出）
./build/ascend_decoder -i video.mp4 --hw -v

# 强制软件解码
./build/ascend_decoder -i video.mp4 --sw

# 稀疏解码：每个关键帧后额外解 5 个 P 帧（降低 VDEC 负载；见「解码帧型与稀疏解码」）
./build/ascend_decoder -i rtsp://127.0.0.1:8554/live --hw --decode-mode 2 --sparse-tail 5

# 只解关键帧（等价 --decode-mode 2 --sparse-tail 0）
./build/ascend_decoder -i video.mp4 --hw --keyframe-only

# 手动指定 JPEG 质量（1-31，越小越清晰）与 UDP 传输
./build/ascend_decoder -i rtsp://127.0.0.1:8554/live -q 3 -t udp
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
| `--decode-mode <0\|1\|2>` | 解码帧型：`0`全解 / `1`仅I/P（软解生效）/ `2`稀疏（关键帧+tail） | `-1`（全解） |
| `--sparse-tail <n>` | `decode-mode=2` 时每关键帧后额外解 n 个 P 帧（`-1`=按 target 自动） | `-1` |
| `--keyframe-only` | 只解关键帧（等价 `--decode-mode 2 --sparse-tail 0`） | 关闭 |
| `-v` | 显示解码器等详细信息 | 关闭 |
| `-h, --help` | 显示帮助 | — |

## 图片命名

按保存时刻生成文件名（含毫秒与序号，避免重名）：

```text
captures/20260901_143523_012_0000.jpg
         └─ 年 月 日 时 分 秒 毫秒 序号
```

## 工作原理

1. 打开输入并探测流信息，找到视频流
2. 按编码类型选择解码器：优先 `h264_ascend` / `h265_ascend`，否则回退软解（`--hw` 可强制）
3. 创建 FFmpeg 内置 MJPEG 编码器，配置 `swscale` 完成 解码格式 → JPEG 格式 转换
4. 主循环：读帧（内部读包 → 昇腾硬解）→ 按保存间隔截帧 → 转码 JPEG → 按保存时间命名写文件
5. RTSP 断线自动重连（默认最多 3 次）
6. `Ctrl+C` 安全退出并打印统计

## 项目结构

```text
ascend_decoder/
├── include/
│   ├── decoder.h                  # 共享解码核心 API（lib 公共头，外部 C++ include）
│   ├── log.hpp                    # 诊断日志接口（ASCEND_DEC_LOG）
│   └── py_ascend_decoder_bind.hpp # pybind11 模块 RtspDecoder 类声明（内部）
├── src/
│   ├── decoder.cpp                # 共享解码核心实现
│   ├── log.cpp                    # 诊断日志实现（JSONL 汇总/逐帧/CPU 采样）
│   ├── ascend_decoder.cpp         # CLI 主程序（参数解析 + JPEG 存图）
│   └── py_ascend_decoder_bind.cpp # pybind11 模块实现 + 模块注册
├── CMakeLists.txt                # CMake 构建配置（含 libvideodec-c++.so 共享库）
├── build.sh                      # 一键构建脚本（cli / lib / py / all）
├── docs/
│   ├── OPTIMIZATION.md           # 优化建议、已完成项与后续规划
│   ├── TROUBLESHOOTING.md        # 故障排查记录（现象 / 原因 / 处理 / 验证）
│   └── TEST_REPORT.md            # 测试报告（容量 / 实时性 / 限速验证）
├── ffmpeg/
│   └── ffmpeg_build.ascend.sh    # 昇腾官方 FFmpeg 编译脚本（n4.4.1 + 官方补丁）
├── skills/
│   └── decoder-log-analysis/     # 诊断日志分析 skill（流程 + 字段口径 + 报告脚本 + 自测）
├── test/                         # 测试 / 压测脚本
│   ├── stress_decode.py          #   多路压测 + 断流注入 + RSS 观测
│   ├── repro_py_videodec_ascend.py  #   现场复现 / 出帧验证（直连或现申请 RTSP）
│   ├── probe_hw_concurrency.py   #   硬解通道容量探针（并发 / 阶梯保持 / channel_id 验证）
│   ├── probe_ascend_capacity.py  #   容量/延迟/内存探针（info/latency/capacity/latency-frames）
│   ├── decoder_utils.py          #   批量开流 open_many（channel_id 按 device 自动分配）
│   └── capacity_modes.py         #   fps 定值下三档 decode_mode 容量测试（每 device 分布）
├── build/                        # 构建目录（不纳入版本管理）
│   ├── cpp/                      #   cli / lib 的 CMake 构建树
│   ├── py/                       #   py 模块的 CMake 构建树
│   ├── ascend_decoder            #   CLI 可执行文件
│   ├── libvideodec-c++.so        #   共享解码核心（C++ 链接）
│   └── py_videodec.so            #   pybind11 模块（import py_videodec）
└── README.md
```
