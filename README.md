# ascend_decoder — 昇腾硬解码取帧工具

基于 **VisionSDK DVPP VDEC**（`h264_visionsdk` / `h265_visionsdk`）的昇腾硬解码取帧工具：
解码本地视频或 RTSP 流，把画面保存为 JPEG 图片（按保存时刻命名），并提供 CLI、C++ 共享库、Python 模块三种产物。

## 快速开始

```bash
# 1) 构建（CLI / lib 本机可编；py 模块需昇腾容器）
bash build.sh cli
bash build.sh py

# 2) CLI：解码本地文件，每秒存 1 张到 captures/
./build/ascend_decoder -i video.mp4

# 3) Python 模块：返回最新帧 BGR numpy (H, W, 3)，空帧返回 None
PYTHONPATH=build python3 - <<'PY'
import py_videodec
dec = py_videodec.RtspDecoder("rtsp://ip:8554/live", target_fps=2.0)
frame = dec.decode_frame()
dec.release()
PY
```

运行前需设置 `LD_LIBRARY_PATH`（昇腾运行库及可选依赖前缀），并确保
`libvideodec-c++.so` 与可执行文件/`py_videodec.so` 同目录或可被加载；详见
[`docs/USAGE.md`](docs/USAGE.md)「运行环境」。

## 主要特性

- 优先使用昇腾硬解，失败自动回退软解；支持本地文件与 RTSP 流，断线自动重连
- 低延迟拉流、后台最新帧槽、`target_fps` 固定到期节拍限速
- 解码帧型与解复用层稀疏解码（`decode_mode` / `sparse_tail`）
- JSONL 诊断日志 `ASCEND_DEC_LOG` 与离线分析 skill
- 图片按保存时刻命名（JPEG 输出）

## 文档导航

| 文档 | 内容 |
|---|---|
| [`docs/USAGE.md`](docs/USAGE.md) | 依赖与构建、CLI 参数、C++ / Python API、部署、环境变量、测试与探针脚本 |
| [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) | 工作原理、项目结构、多路并发与重连、稀疏解码、出帧完整性 |
| [`docs/DIAGNOSTICS.md`](docs/DIAGNOSTICS.md) | `ASCEND_DEC_LOG` 开关、字段口径、判读速查与离线分析 |
| [`docs/TROUBLESHOOTING.md`](docs/TROUBLESHOOTING.md) | 故障排查（症状 → 原因 → 处理 → 验证） |
| [`docs/TEST_REPORT.md`](docs/TEST_REPORT.md) | 容量、实时性与限速测试报告 |
| [`docs/OPTIMIZATION.md`](docs/OPTIMIZATION.md) | 优化建议、已完成项与后续规划 |
| [`docs/CHANGELOG.md`](docs/CHANGELOG.md) | 版本记录、tag 对应提交与版本号递增口径 |

## 目录概览

- `include/`、`src/`：共享解码核心、CLI 与 pybind11 模块（产物输出到 `build/`）
- `test/`：多路压测、容量/延迟探针与现场复现脚本
- `scripts/env.sh`：运行环境初始化（检测 toolkit，导出 `LD_LIBRARY_PATH`、`PYTHONPATH`）
- `skills/decoder-log-analysis/`：诊断日志分析 skill
- `skills/nvr-verify-stage-a/`：源端/NVR 侧基线取证 skill（验证流程阶段 A：抓包/协议栈采样与事件记录）
- `docs/`：详细文档（见「文档导航」）

依赖与完整构建方式见 [`docs/USAGE.md`](docs/USAGE.md)；完整目录结构见
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md)「项目结构」。
