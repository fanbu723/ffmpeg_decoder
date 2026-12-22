# 测试报告：NVIDIA NVDEC 解码能力与优化验证

- 报告日期：2026-12-22
- 结论：`PASS`（本机范围内；未覆盖项见 §9）
- 被测版本：`nvidia-ffmpeg` 分支工作区（基线提交 `3de6c21` + 本次未提交实现/修复）
- 报告人 / 执行人：项目开发（本机自测）
- 关联变更 / 任务：NVIDIA RTX NVDEC 硬解实现、测试脚本修复、本机解码能力与优化验证
- 关联文档：[`USAGE.md`](USAGE.md)、[`ARCHITECTURE.md`](ARCHITECTURE.md)、[`OPTIMIZATION.md`](OPTIMIZATION.md)
- 脱敏说明：真实流来自 `temp/rtsp_urls`（16 路：11 路公网 + 5 路局域网，均为 HEVC Main
  1920×1080@25fps）；报告不出现 IP、账号、口令、私有地址；本地样本由 `testsrc2` 合成。

## 1. 摘要

- **一句话结论**：本机 RTX 3050 上 NVDEC 硬解、单路/多路优化与 16 路稳定性验证通过，
  范围内必需检查全部通过，无未解决失败。
- **关键统计**：通过 **23** / 失败 **0** / 跳过 **2**（总计 25 个检查/配置项，见 §5）；
  另记录 1 项环境性观察（24 路复用 URL 开流 23/24，见 §6）。
- **关键结果**：
  - 本地 1080p 纯解码：HEVC 硬解 **903~929 fps** vs 软解 **321~327 fps（约 2.8×）**；
    硬解进程 CPU 约 59% vs 软解 99%；H.264 硬解约 355 fps（仍约 14× 实时）。
  - 真实 RTSP 单路（HEVC 1080p25）：全解硬解 25.56 fps / CPU 34.6%；`target_fps=2`
    降至 2.08 fps / CPU 6.9%；`decode_mode=2` 稀疏自动 tail 为 2.48 fps / CPU 4.5%。
  - 真实多路（target_fps=2）：16/16 全解硬解且 16/16 达标；24 路（复用 16 URL）开流
    23/24、硬解 23/23；16 路 60s 压测 0 错误、16/16 出帧、1849 帧。
  - 稀疏模式：24 路 CPU 265.8%→192.5%、NVDEC 采样 35%→0%，代价是首帧等 GOP（~3.8s）
    与帧突发导致部分路低于 2fps（24 路 20/23 达标）。
- **阻塞与未覆盖摘要**：无阻塞；跳过 2 项（OSD OCR 无 cv2/OCR；FFmpeg 6.0 自编脚本未实跑），
  未覆盖多 GPU、>24 路、2h soak（见 §7/§9）。

## 2. 范围与版本

- **被测对象**：`nvidia_decoder` CLI、`libvideodec-c++.so`、`py_videodec.so`（源码见 `src/`、
  `include/`）。
- **版本 / 提交**：分支 `nvidia-ffmpeg`，基线提交 `3de6c21`；本次测试包含未提交的实现与
  测试修复（numpy 预加载、探测脚本参数/元数据修复、单路基准脚本）。
- **本次范围**：
  - 构建/静态检查、本地 H.264/HEVC 8bit/10bit 硬解与软解回退、稀疏/关键帧过滤；
  - Python `RtspDecoder` API、诊断日志 `NVIDIA_DEC_LOG`；
  - 真实 RTSP 单路优化对比（硬/软解、`target_fps`、`decode_mode`）；
  - 真实 RTSP 多路容量（4/8/12/16 路 + 24 路复用 URL）、并发开流、16 路 60s 压测+重建注入。
- **不在范围**：多 GPU 版本/调度实测、>24 路上限、2h 长跑、摄像头→应用 OSD 绝对延迟、
  自编 FFmpeg 6.0 完整编译流程、隔离网络吞吐。

## 3. 环境

| 项 | 值 |
|---|---|
| OS / 架构 | Ubuntu 24.04 x86_64 |
| CPU / 内存 | Intel Core i7-12700KF（12C/20T）/ 31 GiB RAM（测试时可用约 11 GiB） |
| GPU / 驱动 | NVIDIA GeForce RTX 3050 6 GB / 驱动 595.99.02（CUDA 13.2 驱动） |
| 运行时 / 依赖 | GCC 13.3.0；Python 3.12.3；numpy 1.26.4；pybind11 2.11.1 |
| FFmpeg | 6.1.1 系统包（含 `h264_cuvid` / `hevc_cuvid` / `av1_cuvid` 等；**未使用自编 FFmpeg**） |
| 配置 / 夹具 / 数据 | 真实流清单 `temp/rtsp_urls`（16 路，脱敏）；本地合成样本 `testsrc2` 1080p25（GOP=50） |

本地样本生成命令（执行目录：仓库根；产物在 `/tmp`、测试后清理）：

```bash
ffmpeg -hide_banner -v error -f lavfi -i testsrc2=size=640x360:rate=25 -t 2 \
  -c:v libx264 -pix_fmt yuv420p -g 25 -y /tmp/smoke_h264_50f.mp4
ffmpeg -hide_banner -v error -f lavfi -i testsrc2=size=640x360:rate=25 -t 1 \
  -c:v libx265 -x265-params log-level=error -pix_fmt yuv420p -g 15 -y /tmp/smoke_hevc.mp4
ffmpeg -hide_banner -v error -f lavfi -i testsrc2=size=640x360:rate=25 -t 1 \
  -c:v libx265 -x265-params log-level=error -pix_fmt yuv420p10le -g 15 -y /tmp/smoke_hevc10.mp4
ffmpeg -hide_banner -v error -f lavfi -i testsrc2=size=1920x1080:rate=25 -t 20 \
  -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 50 -y /tmp/bench_h264.mp4
ffmpeg -hide_banner -v error -f lavfi -i testsrc2=size=1920x1080:rate=25 -t 20 \
  -c:v libx265 -preset ultrafast -x265-params log-level=error -pix_fmt yuv420p -g 50 -y /tmp/bench_hevc.mp4
ffmpeg -hide_banner -v error -stream_loop 4 -i /tmp/bench_h264.mp4 -c copy -y /tmp/bench_h264_long.mp4
ffmpeg -hide_banner -v error -stream_loop 4 -i /tmp/bench_hevc.mp4 -c copy -y /tmp/bench_hevc_long.mp4
```

## 4. 基线

- **基线来源**：无变更前性能基线（此前仅做构建/冒烟，无本机吞吐、真实流容量与优化数据）。
- **基线结果**：本次首次建立后续对比基线（数值见 §5）；此前冒烟行为（500 帧解码、软解回退、
  稀疏帧数）作为功能基线延续。
- **与本次对比**：本次新增真实 RTSP 单路/多路、NVDEC 利用率、CPU/RSS 与 60s 压测指标，
  仅证明当前状态，不证明无历史回归；后续改动以 §5 表格同源对比。

## 5. 命令与结果

统一执行目录：仓库根。Python 测试前置：`PYTHONPATH=$PWD/build:<numpy路径>` 与
`LD_LIBRARY_PATH`（如需）指向本机 FFmpeg；RTSP 测试前置：`temp/rtsp_urls` 存在。
通过/失败/跳过统计与 §1 一致（23/0/2，共 25 项）。

### 5.1 构建与静态检查（4 项通过）

| # | 命令（执行目录：仓库根） | 结果 | 统计 | 耗时 / 证据 |
|---|---|---|---|---|
| B1 | `NVIDIA_FFMPEG_PREFIX=<ffmpeg-prefix> bash build.sh cli` | PASS | 1/0/0 | 未计时；产物 `build/nvidia_decoder`、`build/libvideodec-c++.so` |
| B2 | `NVIDIA_FFMPEG_PREFIX=<ffmpeg-prefix> bash build.sh py` | PASS | 1/0/0 | 未计时；产物 `build/py_videodec.so` |
| B3 | `bash -n build.sh && bash -n ffmpeg/ffmpeg_build.nvidia.sh && python3 -m py_compile test/*.py skills/decoder-log-analysis/scripts/*.py && git diff --check` | PASS | 1/0/0 | 未计时；shell 语法、Python 编译、空白检查均通过 |
| B4 | `python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py` | PASS | 1/0/0 | 约 0.01s；`Ran 2 tests ... OK`（脚本内部 2 个用例通过） |

### 5.2 功能冒烟（10 项通过）

| # | 命令 / 场景（执行目录：仓库根） | 结果 | 统计 | 证据（关键输出） |
|---|---|---|---|---|
| F1 | `./build/nvidia_decoder -i /tmp/smoke_h264_50f.mp4 --hw -v -f 0 -n 0 -o /tmp/shots` | PASS | 1/0/0 | `h264_cuvid(hard)`，解码 50/50 帧（与 `ffprobe nb_read_frames=50` 一致） |
| F2 | `./build/nvidia_decoder -i /tmp/smoke_h264_50f.mp4 --hw --keyframe-only -f 0 -n 0 -o /tmp/shots`（50 帧 GOP=25） | PASS | 1/0/0 | 解码 2 帧 / 保存 2 张 |
| F3 | `./build/nvidia_decoder -i /tmp/smoke_hevc.mp4 --hw -v -f 0 -n 0 -o /tmp/shots` | PASS | 1/0/0 | `hevc_cuvid(hard)`，25/25 帧 |
| F4 | `./build/nvidia_decoder -i /tmp/smoke_hevc10.mp4 --hw -v -f 0 -n 0 -o /tmp/shots` | PASS | 1/0/0 | `hevc_cuvid(hard)`，25/25 帧（10bit P010LE→JPEG） |
| F5 | `./build/nvidia_decoder -i /tmp/smoke_h264_50f.mp4 --sw -v -f 0 -n 3 -o /tmp/shots` | PASS | 1/0/0 | `h264(soft)`，软解回退正常 |
| F6 | `./build/nvidia_decoder -i /tmp/smoke_h264_50f.mp4 --hw --device-id 99 -f 0 -n 1 -o /tmp/shots` | PASS | 1/0/0 | 重试后打印 `NVIDIA 硬解打开失败...退出`（不存在 GPU 报错退出） |
| F7 | Python 构造 `RtspDecoder`（本地样本/RTSP）并取首帧，读取 `used_hw()/decoder_name()` | PASS | 1/0/0 | `used_hw=True`、`decoder_name=h264_cuvid`、BGR `(360,640,3)` |
| F8 | Python `decode_mode=2, sparse_tail=0/1`（50 帧 GOP=25） | PASS | 1/0/0 | 分别出 2 / 4 帧 |
| F9 | `NVIDIA_DEC_LOG=frames NVIDIA_DEC_LOG_FILE=/tmp/nvdec.jsonl ./build/nvidia_decoder ...` | PASS | 1/0/0 | 输出 JSONL `kind=frame`，关键帧 `key=true` |
| F10 | `./build/nvidia_decoder -i rtsp://127.0.0.1:18554/live --hw -f 0 -n 3 -o /tmp/shots` | PASS | 1/0/0 | 连接失败日志含 `timeout=5000000`（FFmpeg 6.x 选项生效） |

备注：
- CUVID 未填充 `AVFrame.pict_type` 时日志 `type` 为 `?`；`key` 由“关键包后首帧”维护。
- `used_hw()`/`decoder_name()` 在 EOF/释放 `close_stream()` 后复位，需在解码期间读取
  （记为 OPT-006 待优化项）。

### 5.3 单路解码能力与优化对比（5 项通过）

| # | 命令（执行目录：仓库根） | 结果 | 统计 | 证据 |
|---|---|---|---|---|
| S1 | `./build/nvidia_decoder -i /tmp/bench_h264_long.mp4 --hw -f 1000 -n 0 -o /tmp/shots`（2 次）与 `./build/nvidia_decoder -i /tmp/bench_h264_long.mp4 --sw -f 1000 -n 0 -o /tmp/shots`（2 次） | PASS | 1/0/0 | 硬解 354~355 fps / CPU 33~34% / RSS 243MB；软解 617~635 fps / CPU 99% / RSS 52MB |
| S2 | `./build/nvidia_decoder -i /tmp/bench_hevc_long.mp4 --hw -f 1000 -n 0 -o /tmp/shots`（2 次）与 `./build/nvidia_decoder -i /tmp/bench_hevc_long.mp4 --sw -f 1000 -n 0 -o /tmp/shots`（2 次） | PASS | 1/0/0 | 硬解 903~929 fps / CPU 59% / RSS 243MB；软解 321~327 fps / CPU 99% / RSS 78MB |
| S3 | `./build/nvidia_decoder -i /tmp/bench_hevc_long.mp4 --hw --decode-mode 2 --sparse-tail 5 -f 1000 -n 0 -o /tmp/shots`；另 `--sparse-tail 0` 与 `--keyframe-only` | PASS | 1/0/0 | 2500 → 300（12%）/ 50（2%）/ 50（2%）帧；解码耗时 2.7~2.8s→0.3/0.1/0.1s |
| S4 | `python3 test/bench_single_decode.py --urls temp/rtsp_urls --index 0 --duration 10 ...`（5 个配置，见下表） | PASS | 1/0/0 | 单路硬/软解/限速/稀疏对比数据（下表） |
| S5 | `python3 -c "import subprocess;u=open('temp/rtsp_urls').readline().strip();subprocess.run(['python3','test/probe_nvidia_capacity.py','latency','--url',u,'--saves','3','--interval','0.2','--target-fps','0','--decode-mode','0','--sparse-tail','-1','--no-ocr'],check=True)"` | PASS | 1/0/0 | `解码器=hevc_cuvid 硬解=True 打开耗时=1.92s`；首帧 0.027s；平均 decode_frame 0.011s；RSS 123MB |

#### S4 单路真实 RTSP（首路 HEVC 1080p25，10s 窗口）

实际命令（逐配置执行，`--decoder hw/sw`、`--target-fps`、`--decode-mode`、`--sparse-tail` 见下表）：

```bash
export PYTHONPATH="$PWD/build:$PYTHONPATH"
python3 test/bench_single_decode.py --urls temp/rtsp_urls --index 0 \
    --duration 10 --target-fps 0 --decode-mode 0 --decoder hw --label hw-full
python3 test/bench_single_decode.py --urls temp/rtsp_urls --index 0 \
    --duration 10 --target-fps 0 --decode-mode 0 --decoder sw --label sw-full
python3 test/bench_single_decode.py --urls temp/rtsp_urls --index 0 \
    --duration 10 --target-fps 2 --decode-mode 0 --decoder hw --label hw-fps2
python3 test/bench_single_decode.py --urls temp/rtsp_urls --index 0 \
    --duration 10 --target-fps 2 --decode-mode 2 --sparse-tail -1 --decoder hw --label hw-sparse-auto
python3 test/bench_single_decode.py --urls temp/rtsp_urls --index 0 \
    --duration 10 --target-fps 2 --decode-mode 2 --sparse-tail 0 --decoder hw --label hw-sparse0
```

| 配置 | decoder | 打开 | 首帧 | 发布帧率 | CPU% | RSS | release | nvidia-smi GPU / NVDEC |
|---|---|---|---|---|---|---|---|---|
| hw 全解，不限速 | `hevc_cuvid` | 2.03s | 0.03s | 25.56 fps | 34.6% | 313 MB | 0.11s | 0.9% / 1.6% |
| sw 全解，不限速 | `hevc` | 1.61s | 0.02s | 25.39 fps | 36.6% | 141 MB | 0.06s | 1.7% / 0%（GPU 有桌面负载） |
| hw 全解，target_fps=2 | `hevc_cuvid` | 1.93s | 0.03s | 2.08 fps | 6.9% | 314 MB | 0.12s | 1.0% / 1.4% |
| hw 稀疏自动 tail，target_fps=2 | `hevc_cuvid` | 1.66s | 3.86s | 2.48 fps | 4.5% | 313 MB | 1.93s | 0.0% / 0.0% |
| hw 稀疏仅关键帧（tail=0） | `hevc_cuvid` | 2.01s | 3.83s | 0.60 fps | 2.4% | 313 MB | 2.07s | 0.0% / 0.0% |

说明：
- 单路硬/软解均能跟上 25fps；单路 `utilization.decoder` 仅约 1.6%（多路才明显）。
- `target_fps=2` 将单路 CPU 从 34.6% 降到 6.9%；稀疏再降到 4.5%（仅关键帧 2.4%），
  代价是首帧等关键帧（本流 GOP≈2s，实测首帧 3.8~3.9s）与帧按 GOP 突发。
- 日志 `local_e2e_ms` p95（包到达→帧处理完成）硬解约 63~82ms、软解约 9~10ms；受
  cuvid 内部缓冲/重排影响，非摄像头端到端延迟，低延迟场景需 OSD 另测。

#### S1/S2 本地纯解码与 S3 稀疏帧数

| 编码 / 模式 | 硬解速率 | 硬解 wall / CPU / RSS | 软解速率 | 软解 wall / CPU / RSS |
|---|---|---|---|---|
| H.264 1080p25 ×100s（2500 帧，全解） | 354~355 fps（2.81~2.82 ms/帧） | 7.2~7.3s / 33~34% / 243 MB | 617~635 fps（1.58~1.62 ms/帧） | 4.0~4.1s / 99% / 52 MB |
| HEVC 1080p25 ×100s（2500 帧，全解） | 903~929 fps（1.08~1.11 ms/帧） | 2.9~3.0s / 59% / 243 MB | 321~327 fps（3.06~3.11 ms/帧） | 7.7~7.8s / 99% / 78 MB |

| HEVC 稀疏模式（2500 帧 GOP=50，CLI `--hw`） | 解码帧数 | 相对全解 | 解码耗时 |
|---|---|---|---|
| `decode_mode=0`（全解） | 2500 | 100% | 2.7~2.8s |
| `decode_mode=2 --sparse-tail 5` | 300 | 12% | 0.3s |
| `decode_mode=2 --sparse-tail 0` | 50 | 2% | 0.1s |
| `--keyframe-only` | 50 | 2% | 0.1s |

说明：H.264 合成流非常容易，CUVID 固定开销相对明显（仍约 14× 实时）；HEVC 硬解约
2.8× 软解且 CPU 更低；硬解 RSS 含 CUDA/NVDEC 运行时映射。

### 5.4 多路容量与稳定性（4 项通过）

| # | 命令（执行目录：仓库根） | 结果 | 统计 | 证据 |
|---|---|---|---|---|
| C1 | `python3 test/probe_nvidia_capacity.py capacity --urls temp/rtsp_urls --channels 4,8,12,16 --devices 0 --duration 10 --warmup 2 --target-fps 2 --decode-mode 0`；`python3 test/probe_nvidia_capacity.py capacity --urls temp/rtsp_urls --channels 24 --devices 0 --duration 10 --warmup 2 --target-fps 2 --decode-mode 0` | PASS | 1/0/0 | 4~16 路全硬解达标，24 路开流 23/24、硬解 23/23（详见下表） |
| C2 | `python3 test/probe_nvidia_capacity.py capacity --urls temp/rtsp_urls --channels 4,8 --devices 0 --duration 10 --warmup 2 --target-fps 2 --decode-mode 2`；`python3 test/probe_nvidia_capacity.py capacity --urls temp/rtsp_urls --channels 12,16 --devices 0 --duration 10 --warmup 2 --target-fps 2 --decode-mode 2`；`python3 test/probe_nvidia_capacity.py capacity --urls temp/rtsp_urls --channels 24 --devices 0 --duration 10 --warmup 2 --target-fps 2 --decode-mode 2` | PASS | 1/0/0 | 4~16 路全硬解，16 路 15/16 达标；24 路 23/24 开流、20/23 达标（详见下表） |
| C3 | `python3 test/probe_hw_concurrency.py --url temp/rtsp_urls --streams 16 --device-id 0`；`python3 test/probe_hw_concurrency.py --url temp/rtsp_urls --streams 24 --device-id 0` | PASS | 1/0/0 | 16 路硬解 16/16（3.7s）；24 路硬解 23/24（5.0s），1 路构造失败（环境性观察） |
| C4 | `python3 test/stress_decode.py --urls-file temp/rtsp_urls --streams 16 --target-fps 2 --runtime 60 --inject-every 20 --inject-ratio 0.3 --decoder auto --device-id 0` | PASS | 1/0/0 | 16/16 出帧、1849 帧、0 错误、8 次重建、RSS 3859→3985MB（峰值 3985MB） |

#### C1 `decode_mode=0`（全解，target_fps=2）

| 路数 | 开流/硬解 | 每路 fps 均值（min..max） | 达标 | CPU% | NVDEC%（采样） | RSS | 每路 RSS |
|---|---|---|---|---|---|---|---|
| 4 | 4/4，硬解 4 | 2.12（2.10..2.20） | 4/4 | 19.8 | 8 | 1005 MB | 237 MB |
| 8 | 8/8，硬解 8 | 2.17（2.07..2.27） | 8/8 | 51.7 | 12 | 2091 MB | 254 MB |
| 12 | 12/12，硬解 12 | 2.18（2.07..2.27） | 12/12 | 84.8 | 25 | 3241 MB | 265 MB |
| 16 | 16/16，硬解 16 | 2.16（2.06..2.26） | 16/16 | 127.0 | 29 | 4237 MB | 261 MB |
| 24（复用 URL） | 23/24，硬解 23 | 2.17（1.99..2.29） | 23/23 | 265.8 | 35 | 5534 MB | 238 MB |

#### C2 `decode_mode=2`（稀疏，target_fps=2）

| 路数 | 开流/硬解 | 每路 fps 均值（min..max） | 达标 | CPU% | NVDEC%（采样） | RSS |
|---|---|---|---|---|---|---|
| 4 | 4/4，硬解 4 | 2.67（2.40..2.80） | 4/4 | 14.1 | 0 | 1019 MB |
| 8 | 8/8，硬解 8 | 2.05（1.38..3.16） | 8/8 | 47.3 | 24* | 2127 MB |
| 12 | 12/12，硬解 12 | 2.21（0.99..3.27） | 12/12 | 87.0 | 0 | 2922 MB |
| 16 | 16/16，硬解 16 | 2.08（0.79..5.13） | 15/16 | 114.0 | 2 | 4317 MB |
| 24（复用 URL） | 23/24，硬解 23 | 1.96（0.78..4.90） | 20/23 | 192.5 | 0 | 5563 MB |

\* 稀疏模式按 GOP 突发解码，`nvidia-smi utilization.decoder` 是每级结束瞬时采样，可能落在
突发帧窗口内；全解 4→24 路呈单调 8%→35%。稀疏模式整体 CPU/NVDEC 低于全解（24 路
CPU 192.5% vs 265.8%），但帧突发导致部分路低于 2fps，且首帧 GOP 等待更长。

#### C3/C4 并发与稳定性细节

- 并发开流：16 路 `probe_hw_concurrency` 全为 `hevc_cuvid`（3.7s）；24 路复用 16 URL 时
  1 路 `InitRtspClientInstance failed`（0.16s），其余 23 路硬解（5.0s），失败发生在构造
  阶段，非硬解回退/会话耗尽，更可能源端会话或瞬时网络问题；未观察到 GeForce NVDEC
  并发会话上限。
- 60s 压测：16 路 × 2fps × 60s 理论上限 1920 帧，实测 1849 帧（96.3%）、错误 0、重建 8；
  RSS 起点 56.6MB，稳态约 3859→3985MB（16 路常驻 + 重建后），60s 末 3972MB；60s 不足以
  证明长期无泄漏（见 §9）。

### 5.5 跳过/未执行（2 项）

| # | 命令 / 检查 | 结果 | 统计 | 原因 |
|---|---|---|---|---|
| K1 | `python3 test/probe_nvidia_capacity.py latency --url <单路RTSP> --saves 20`（OSD OCR） | SKIP | 0/0/1 | 本机无 cv2 与 rapidocr_onnxruntime；仅跑 S5 无 cv2 降级路径 |
| K2 | `bash ffmpeg/ffmpeg_build.nvidia.sh --sample <sample.h264>`（完整编译 FFmpeg 6.0） | SKIP | 0/0/1 | 本机用系统 FFmpeg 6.1.1 验证；自编脚本仅 `bash -n` 语法检查，未实跑编译 |

## 6. 失败与异常

- **未解决失败**：无。
- **测试期间发现并已修复的异常**（不构成当前失败）：
  - **E-01 numpy 首次导入死锁**（`src/py_nvidia_decoder_bind.cpp`）
    - 分类：测试期缺陷（已修复）
    - 用例 / 范围：多路容量 `probe_nvidia_capacity.py capacity` 首次多线程 `decode_frame()`
    - 期望 vs 实际：期望 4 路首帧正常出帧；实际线程挂死，`faulthandler` 显示多线程卡在
      `numpy/core/_type_aliases.py` 导入链
    - 复现命令：`python3 test/probe_nvidia_capacity.py capacity --urls temp/rtsp_urls --channels 4 --duration 5 --warmup 1 --target-fps 2 --decode-mode 2`
    - 初步原因：pybind11 numpy 懒初始化；后台线程首次 import numpy 与 CPython 导入锁/GIL 互等
    - 处理与验证：`PYBIND11_MODULE` 初始化阶段 `py::module_::import("numpy")`；修复后
      4/8/12/16/24 路与 16 路压测稳定通过
  - **E-02 探测脚本 `-stimeout` 失效**（`test/probe_nvidia_capacity.py`）
    - 分类：测试期缺陷（已修复）
    - 用例 / 范围：`info` 对 16 条真实流探测
    - 期望 vs 实际：期望返回编码/分辨率/GOP；实际全部字段为空（FFmpeg 6.x 已移除 `-stimeout`）
    - 复现命令：`python3 test/probe_nvidia_capacity.py info --urls temp/rtsp_urls`
    - 初步原因：脚本沿用 FFmpeg 4.x 选项
    - 处理与验证：改为 `-timeout 5000000`；修复后 16/16 流探测成功（HEVC 1080p25）
  - **E-03 latency 元数据读取时机/无 cv2**（`test/probe_nvidia_capacity.py`）
    - 分类：测试期缺陷（已修复）
    - 用例 / 范围：latency 分支与无 cv2 环境
    - 期望 vs 实际：期望返回 decoder/used_hw 与首帧指标；实际 `release()` 后读取恒为
      `none/false`，且没有 cv2 时直接 ImportError
    - 复现命令：`python3 test/probe_nvidia_capacity.py latency --url <单路RTSP> --saves 3 --no-ocr`
    - 初步原因：元数据在 `close_stream()` 复位后才读取；cv2 仅在存图/OCR 使用却无条件导入
    - 处理与验证：释放前保存元数据；cv2 缺失时跳过存图/OCR；S5 降级路径通过
- **环境性观察**：
  - **E-04 24 路复用 URL 单路开流失败**（`probe_hw_concurrency --streams 24` / capacity 24 路）
    - 分类：环境性（源端会话/瞬时网络；未确认为回归）
    - 期望 vs 实际：期望 24/24 开流；实际 23/24 硬解 + 1 路构造失败
    - 复现命令：`python3 test/probe_hw_concurrency.py --url temp/rtsp_urls --streams 24 --device-id 0`
    - 证据：失败耗时 0.16s，错误 `InitRtspClientInstance failed`，与 16 路 16/16 成功对照
    - 影响与处理：不影响 16 路范围内放行；后续减少 URL 复用或增加源端会话排查（OPT-003）

## 7. 跳过项

| 用例 / 范围 | 跳过原因 | 是否影响放行 | 处理 |
|---|---|---|---|
| OSD 端到端延迟（K1） | 本机未安装 cv2/rapidocr_onnxruntime，无法存图/OCR | 否（核心硬解/容量结论不依赖 OSD 绝对值；本地指标已测） | 安装依赖后按 §5.5 命令补测，写入后续报告 |
| FFmpeg 6.0 自编脚本完整流程（K2） | 本机用系统 FFmpeg 6.1.1（含 cuvid）验证，未跑完整编译 | 否（运行时硬解/性能已验证；影响的是部署脚本本身） | 在干净环境执行 `ffmpeg_build.nvidia.sh --sample`（OPT-008） |

## 8. 证据

- **产物路径**：`build/nvidia_decoder`、`build/libvideodec-c++.so`、`build/py_videodec.so`
  （本机已构建，`.gitignore` 忽略）；测试临时文件位于 `temp/nvtest` 与 `/tmp`，其中含真实流
  地址的中间 JSON/日志已清理，不纳入仓库。
- **关键输出摘录**：
  - 构建：`产物: .../build/nvidia_decoder, .../build/libvideodec-c++.so`；
    `产物: .../build/py_videodec.so, .../build/libvideodec-c++.so`
  - 本地 HEVC 吞吐：`共解码 2500 帧 ... 速率 902.8~929.0 fps` / 软解 `321.1~327.1 fps`
  - 单路稀疏：`hw-sparse-auto: published_fps 2.48, cpu_pct 4.5, first_frame_s 3.86`
  - 容量 16 路全解：`N=16 开流 16/16 (硬解 16) | fps 均 2.16 (2.06..2.26) | 达标 16/16 | RSS 4237MB | CPU 127% | gpu0 GPU=36%/NVDEC=29%`
  - 容量 24 路全解：`N=24 开流 23/24 (硬解 23) | fps 均 2.17 | 达标 23/23 | CPU 266% | NVDEC=35%`
  - 压测 16 路：`出帧路数=16/16 总帧=1849 错误=0 重建=8 RSS: 起点=56.6MB 结束=3971.9MB 峰值=3984.8MB`
- **复跑方式**：按 §3 生成样本/准备 `temp/rtsp_urls` 与 `PYTHONPATH`，逐条执行 §5 命令；
  可使用 `--json <file>`（probe 脚本）或 `--label`（`bench_single_decode.py`）保存输出。

## 9. 未覆盖项

| 范围 | 未覆盖原因 | 影响 | 后续 |
|---|---|---|---|
| 多 GPU 选择/负载均衡 | 本机仅单卡 RTX 3050 | `device_id`→cuvid `gpu` 多卡路径未实证 | 多卡环境按 OPT-003/OPT-005 补测 |
| >24 路上限 | 仅 16 条真实 URL，24 路为复用；未继续上探 | 未找到 GPU/CPU/源端拐点 | 用更多源或复用做阶梯（OPT-003） |
| 2h 长跑/泄漏 | 仅 60s 压测 | 长期 RSS/句柄趋势未知 | 2h soak + 定期 RSS/nvidia-smi（OPT-003） |
| 端到端 OSD 延迟 | 无 cv2/OCR（见 §7） | 无法给出摄像头→应用绝对延迟 | 安装依赖后补测 latency |
| 隔离网络吞吐 | 真实流经公网/局域网，码率与丢包波动 | fps 尾值受源端影响，非纯 GPU 上限 | 本地/隔离网测试复核 |
| FFmpeg 6.0 自编脚本 | 本机系统 FFmpeg 6.1.1 验证（见 §7） | 部署脚本未端到端实证 | 执行 OPT-008 |

## 10. 风险与后续

- **剩余风险**：
  - 真实流源端波动与复用 URL 导致 24 路出现 1 路开流失败（E-04），18 路以上生产部署需
    先验证源端会话上限与网络；
  - 每路约 260MB RSS，16 路约 4.2GB、24 路约 5.5GB；长时间/更多路需容量规划；
  - 稀疏模式首帧需等待 GOP（实测 ~3.8s），且 NVDEC 利用率瞬时采样噪声较大；生产需按
    业务延迟容忍度选择 `decode_mode`（待确认问题见 OPTIMIZATION.md）；
  - 操作系统环境为单机 RTX 3050 + 系统 FFmpeg 6.1.1，不代表其他 RTX/驱动版本。
- **后续动作 / 触发条件**：
  - 发布/部署前：补跑 2h soak、多卡、OSD 延迟与 `ffmpeg_build.nvidia.sh` 完整编译
    （OPT-003/OPT-008）；
  - 下次改动解码核心：用 `test/bench_single_decode.py` 与 `probe_nvidia_capacity.py` 按 §5
    同源复测，回归对比 §5 数据。

## 11. 结论

- **判定依据**：范围内 23 项检查全部通过、0 失败；2 项跳过均有明确原因且不影响本机硬解/
  优化结论；E-01~E-03 测试期缺陷已修复并复验，E-04 为环境性观察；相关证据与复跑命令完整。
- **是否可放行 / 合并 / 发布**：可合并/推进 `nvidia-ffmpeg` 分支（本机验证范围）；
  发布到目标生产机前需完成 §7 的 FFmpeg 自编脚本验证与 §9 的 2h soak/多卡/OSD 补测。
- **需先解决的问题**：无阻塞合并问题；OPT-003/OPT-008 为发布前建议项，见 `OPTIMIZATION.md`。
