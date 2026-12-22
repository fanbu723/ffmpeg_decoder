# nvidia_decoder — NVIDIA RTX NVDEC 硬解码取帧工具

基于 FFmpeg 的取帧工具：使用 **NVIDIA NVDEC 硬件解码器**（FFmpeg CUVID 解码器
`h264_cuvid` / `hevc_cuvid` 等）解码本地视频或 RTSP 流，把画面保存为 JPEG 图片
（按保存时刻命名），并提供 CLI、C++ 共享库、Python 模块三种产物。

本分支（`nvidia-ffmpeg`）与 `ascend-ffmpeg` / `jetson-ffmpeg` / `sophon-ffmpeg` 分支同构，
面向 **x86_64 + NVIDIA RTX GPU** 平台。

## 快速开始

```bash
# 0) 准备带 nvdec/cuvid 的 FFmpeg（已有可跳过）
bash ffmpeg/ffmpeg_build.nvidia.sh

# 1) 构建（CLI / lib 本机可编；py 模块需 python3-dev + numpy + pybind11）
bash build.sh cli
bash build.sh py

# 2) CLI：解码本地文件，每秒存 1 张到 captures/
./build/nvidia_decoder -i video.mp4

# 3) Python 模块：返回最新帧 BGR numpy (H, W, 3)，空帧返回 None
PYTHONPATH=build python3 - <<'PY'
import py_videodec
dec = py_videodec.RtspDecoder("rtsp://ip:8554/live", target_fps=2.0)
frame = dec.decode_frame()
dec.release()
PY
```

运行前需设置 `LD_LIBRARY_PATH` 包含 FFmpeg-NVIDIA 的 lib（如
`temp/ffmpeg/build/ffmpeg-nvidia/lib`），并确保 `libvideodec-c++.so` 与可执行文件 /
`py_videodec.so` 同目录或可被加载；同时需要 NVIDIA 驱动（`libcuda.so.1` /
`libnvcuvid.so.1`）与 RTX GPU。详见 [`docs/USAGE.md`](docs/USAGE.md)「运行环境」。

## 主要特性

- 优先使用 NVIDIA NVDEC 硬解（`h264_cuvid` / `hevc_cuvid` 等），失败自动回退软解
- 支持本地视频文件与 RTSP 流，断线自动重连
- 多 GPU 选择：`device_id` 对应 CUVID `gpu` 选项 / `nvidia-smi` 的 GPU index
- 低延迟拉流、后台最新帧槽、`target_fps` 固定到期节拍限速
- 解码帧型与解复用层稀疏解码（`decode_mode` / `sparse_tail`）
- JSONL 诊断日志 `NVIDIA_DEC_LOG` 与离线分析 skill
- 图片按保存时刻命名；JPEG 输出使用 FFmpeg 内置 `mjpeg` 编码器

## 硬解解码器映射

| 编码 | FFmpeg CUVID 解码器 |
|---|---|
| H.264 | `h264_cuvid` |
| HEVC / H.265 | `hevc_cuvid` |
| MPEG-1 / MPEG-2 / MPEG-4 | `mpeg1_cuvid` / `mpeg2_cuvid` / `mpeg4_cuvid` |
| VC-1 / VP8 / VP9 / AV1 | `vc1_cuvid` / `vp8_cuvid` / `vp9_cuvid` / `av1_cuvid` |
| MJPEG | `mjpeg_cuvid` |

硬解输出像素格式通常为 `NV12`（8bit）/ `P010LE` / `P016LE`（10/12bit），由 `swscale`
转换为 BGR（Python）/ YUVJ（JPEG）。

## 文档导航

| 文档 | 内容 |
|---|---|
| [`docs/USAGE.md`](docs/USAGE.md) | 依赖与构建、FFmpeg-NVIDIA 编译、CLI 参数、C++ / Python API、部署、环境变量、测试与探针脚本 |
| [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) | 架构、项目结构与职责、多路并发与重连、稀疏解码、出帧完整性 |
| [`docs/DIAGNOSTICS.md`](docs/DIAGNOSTICS.md) | `NVIDIA_DEC_LOG` 开关、字段口径、判读速查与离线分析 |
| [`docs/TROUBLESHOOTING.md`](docs/TROUBLESHOOTING.md) | 故障排查（症状 → 原因 → 处理 → 验证） |
| [`docs/TEST_REPORT.md`](docs/TEST_REPORT.md) | 测试报告：冒烟、单路解码优化、真实 RTSP 容量与 60s 压测（本机 RTX 3050） |
| [`docs/OPTIMIZATION.md`](docs/OPTIMIZATION.md) | 现状快照、优化建议、验收标准与已完成记录 |

## 目录概览

- `include/`、`src/`：共享解码核心、CLI 与 pybind11 模块（产物输出到 `build/`）
- `test/`：多路压测、容量/延迟探针、单路解码基准与现场复现脚本
- `skills/decoder-log-analysis/`：诊断日志分析 skill
- `ffmpeg/ffmpeg_build.nvidia.sh`：带 nvdec/cuvid 的 FFmpeg 6.0 编译脚本
- `docs/`：详细文档（见「文档导航」）

依赖与完整构建方式见 [`docs/USAGE.md`](docs/USAGE.md)；完整目录结构见
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md)「项目结构与职责」。
