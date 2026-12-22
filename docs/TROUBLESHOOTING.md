# 故障排查（Troubleshooting）

本文件按「症状 → 原因 → 处理 → 验证」记录 `nvidia-ffmpeg` 在构建、运行、容量压测与
日志分析中会遇到的问题。文中 RTSP 地址、账号、IP 等均为占位符。

- 项目概览与快速开始：`README.md`
- 用法 / 构建 / API：`docs/USAGE.md`
- 诊断日志字段 / 判定速查：`docs/DIAGNOSTICS.md`
- 测试记录：`docs/TEST_REPORT.md`
- 优化建议：`docs/OPTIMIZATION.md`

---

## 快速索引

| 症状 | 章节 |
|---|---|
| 全部软解 / `used_hw()` 为 false / `decoder` 不是 `*_cuvid` | 1.1 |
| 构建时找不到 NVIDIA FFmpeg，或链到系统 FFmpeg | 1.2 |
| `ffmpeg_build.nvidia.sh` 编译失败 / ffnvcodec 找不到 | 1.3 |
| 找不到 `h264_cuvid` / `hevc_cuvid` 或 hwaccel 无 `cuda` | 1.4 |
| `import py_videodec` 失败 / CMake 找不到 pybind11 | 1.5 |
| 海康 openUrl `PLAY 500` 初始化失败 | 2.1 |
| 高并发下部分路回退软解 / 打开硬解失败 | 2.2 |
| 多卡选错 GPU / 显存不足 | 2.3 |
| EOF 少尾帧、丢包、mp4 只出部分帧 | 3.1 |
| `decode_mode=1/2` 效果不明显 | 3.2 |
| 稀疏模式出帧低于 target_fps | 3.3 |
| 低频取帧画面越来越旧 | 4.1 |
| 多路启动极慢 / 主线程饿死 | 4.2 |
| 出图间隔不稳定 / 落后 | 4.3 |
| 长跑内存增长 / 断流重连 / 释放卡住 | 5 |
| `NVIDIA_DEC_LOG` 没输出 / 字段看不懂 | 6 |
| `nvidia-smi` 字段对不上 / 利用率采集 | 7 |

---

## 1. 构建与运行环境

### 1.1 运行时报大量软解、硬解数为 0

- **现象**：`decoder` 为 `h264`/`hevc` 而非 `h264_cuvid`/`hevc_cuvid`；`used_hw()` 返回
  `false`；`nvidia-smi` 的 `utilization.decoder` 为 0。
- **原因**：
  1. 运行时加载了系统 FFmpeg（如 `libavcodec.so.60` 来自 `/usr/lib`），而系统 FFmpeg
     未编译 cuvid 或运行时先被 ld.so 找到；
  2. 没有 NVIDIA 驱动/设备权限（容器未挂载 `/dev/nvidia*` 或缺少 `libnvcuvid`）。
- **处理**：
  - 确认产物 RPATH / `LD_LIBRARY_PATH` 指向带 cuvid 的 FFmpeg：

    ```bash
    export NVIDIA_FFMPEG_PREFIX=$PWD/temp/ffmpeg/build/ffmpeg-nvidia
    export LD_LIBRARY_PATH="$NVIDIA_FFMPEG_PREFIX/lib:${LD_LIBRARY_PATH:-}"
    ```

  - 容器运行时加 `--gpus all`（或 `runtime: nvidia`）。
- **验证**：`$NVIDIA_FFMPEG_PREFIX/bin/ffmpeg -hide_banner -decoders | grep -E 'h264_cuvid|hevc_cuvid'`
  有输出；日志 `decoder` 为 `h264_cuvid`/`hevc_cuvid`，`hw` 为 `true`。

### 1.2 构建时找不到 NVIDIA FFmpeg

- **现象**：`build.sh py` 报 `找不到 NVIDIA FFmpeg`；或链接到系统 libavcodec 运行后无硬解。
- **原因**：FFmpeg 前缀未命中。`build.sh` 查找顺序：
  `NVIDIA_FFMPEG_PREFIX` → `/app/ffmpeg-nvidia` → `temp/ffmpeg/build/ffmpeg-nvidia`。
- **处理**：

  ```bash
  NVIDIA_FFMPEG_PREFIX=$PWD/temp/ffmpeg/build/ffmpeg-nvidia bash build.sh cli
  NVIDIA_FFMPEG_PREFIX=$PWD/temp/ffmpeg/build/ffmpeg-nvidia bash build.sh py
  ```

- **验证**：构建输出首行为 `==> 使用 FFmpeg: .../ffmpeg-nvidia`。

### 1.3 `ffmpeg_build.nvidia.sh` 编译失败

- **现象**：`pkg-config` 找不到 `ffnvcodec`，或 configure 报 nvdec/cuvid 不可用。
- **原因**：nv-codec-headers 未安装/版本不满足（FFmpeg 6.0 需 `ffnvcodec >= 12.0.16.0`），
  或 tag 与驱动过新不匹配。
- **处理**：脚本会克隆 `nv-codec-headers` 到 `temp/ffmpeg/build/src/nv-codec-headers` 并
  安装到 `temp/ffmpeg/build/nv-code/`；老驱动可指定较低 tag：

  ```bash
  NV_CODEC_HEADERS_TAG=n12.0.16.0 bash ffmpeg/ffmpeg_build.nvidia.sh
  ```

- **验证**：脚本末尾打印 `h264_cuvid / hevc_cuvid / cuda` 检查通过。

### 1.4 找不到 cuvid 解码器或 hwaccel

- **现象**：`ffmpeg -decoders` 无 `h264_cuvid`/`hevc_cuvid`，或 `-hwaccels` 无 `cuda`。
- **原因**：FFmpeg 未启用 `--enable-nvdec --enable-cuvid`，或未找到 ffnvcodec。
- **处理**：用仓库脚本重新编译；确认 configure 参数含 `--enable-nvdec --enable-cuvid`。
- **验证**：

  ```bash
  "$NVIDIA_FFMPEG_PREFIX/bin/ffmpeg" -hide_banner -decoders | grep -E 'h264_cuvid|hevc_cuvid'
  "$NVIDIA_FFMPEG_PREFIX/bin/ffmpeg" -hide_banner -hwaccels | grep cuda
  ```

### 1.5 `import py_videodec` 失败 / CMake 报错

- **现象**：`ModuleNotFoundError`、`ImportError: libvideodec-c++.so` 找不到、
  CMake 找不到 `pybind11`。
- **原因**：`PYTHONPATH` 未含 `build/`；`libvideodec-c++.so` 不在同目录或
  `LD_LIBRARY_PATH`；未安装 pybind11/numpy。
- **处理**：

  ```bash
  export PYTHONPATH="$PWD/build:${PYTHONPATH:-}"
  export LD_LIBRARY_PATH="$PWD/temp/ffmpeg/build/ffmpeg-nvidia/lib:${LD_LIBRARY_PATH:-}"
  ls build/py_videodec.so build/libvideodec-c++.so
  ```

- **验证**：`python3 -c "import py_videodec; print(py_videodec.__file__)"`。

---

## 2. 运行期问题

### 2.1 海康 openUrl `PLAY 500`

- **现象**：打开 RTSP 时 `method PLAY failed: 500`。
- **原因**：历史上限制 `allowed_media_types=video` 只 SETUP 视频轨，海康网关要求 SDP
  所有轨 SETUP 完才放行。
- **处理**：本实现打开 RTSP 时**不设置** `allowed_media_types`（默认全部轨），已修复；
  如仍出现，用 `test/repro_py_videodec_nvidia.py --url ...` 复现并抓包确认。
- **验证**：`decode_frame()` 能持续返回非空帧；`NVIDIA_DEC_LOG=frames` 中有 `kind=frame`。

### 2.2 高并发下部分路回退软解 / 硬解打开失败

- **现象**：日志出现 `NVIDIA 硬解打开失败(...)` 后 `回退软解`；`used_hw=False`。
- **原因**：NVIDIA 驱动/GPU 的 NVDEC 并发会话数限制、显存或 CUDA context 创建失败、
  或 `device_id` 指定了不存在的 GPU。
- **处理**：
  - 检查 `nvidia-smi` 确认 GPU index 与显存占用；
  - 用 `test/probe_hw_concurrency.py --ladder --batch 1` 实测本机稳态并发硬解上限；
  - 超出上限的路由上层分流到其他 GPU（`device_id`）或使用 `decode_mode=2` 降低负载。

### 2.3 多卡选错 GPU / 显存不足

- **现象**：`CUDA_ERROR_INVALID_DEVICE: invalid device ordinal` 或显存 OOM。
- **处理**：`device_id` 从 0 起，与 `nvidia-smi -L` 的 GPU 顺序一致；多卡用
  `device_id=0/1/...` 分配（`test/decoder_utils.py::open_many(device_id=[0,1])` 可轮询）。
  也可用 `CUDA_VISIBLE_DEVICES` 限制进程可见 GPU。

---

## 3. 解码行为与稀疏模式

### 3.1 EOF 少尾帧、丢包、mp4 只出部分帧

- **原因与处理**：几类问题已修复，勿回退：
  - EOF 时送 `flush(NULL)` 并排空到 `AVERROR_EOF`；
  - `send_packet` 返回 `EAGAIN` 时保留包重试，不丢包；
  - 本地文件不设 `AVFMT_FLAG_NOBUFFER`（避免 B 帧 PTS 乱序丢帧）；仅 RTSP 设置低延迟。
- **验证**：对本地 mp4 解码帧数应与 `ffprobe -count_frames` 一致，例如：

  ```bash
  rm -rf /tmp/shots && ./build/nvidia_decoder -i /tmp/test.mp4 --hw -f 0 -n 0 -o /tmp/shots
  ls /tmp/shots | wc -l
  ffprobe -v error -count_frames -select_streams v:0 \
      -show_entries stream=nb_read_frames -of default=nw=1 /tmp/test.mp4
  ```

### 3.2 `decode_mode=1/2` 效果不明显

- **原因**：`decode_mode=1` 仅设置 `skip_frame`，CUVID 是否支持取决于 FFmpeg/驱动；
  `decode_mode=2` 才在解复用层丢弃非关键包，确定降低送入 NVDEC 的包数。
- **处理**：低频取帧请用 `decode_mode=2`，可配 `sparse_tail`（`-1` 自动按
  `target_fps×GOP` 估算）。
- **验证**：`NVIDIA_DEC_LOG=summary` 观察 `decoded_fps`/`sparse_dropped`；或对 GOP=50 的
  50 帧样本 `--keyframe-only` 应只解 2 帧（GOP 关键帧数）。

### 3.3 稀疏模式出帧低于 target_fps

- **原因**：GOP 周期来自摄像头，稀疏模式每 GOP 只解 `1+tail` 帧；`py` 端在稀疏模式会
  关闭 worker 限速，避免突发帧被再次砍掉。
- **处理**：增大 `sparse_tail`（如 2~5）或改用 `decode_mode=0`；确认 `target_fps` 与摄像头
  GOP 匹配（`NVIDIA_DEC_LOG=summary` 看 `gop_ms`）。

---

## 4. 实时性与延迟

### 4.1 低频取帧画面越来越旧

- **原因与处理**：后台线程全速消费 socket，最新帧槽只保留最新帧；`decode_frame()` 返回
  最新帧（低频调用天然去重）。若仍滞后，查 `slot_age_ms`、网络/源端或 `target_fps` 限速。

### 4.2 多路启动极慢 / 主线程饿死

- **原因**：构造 `RtspDecoder` 需要打开 RTSP + 初始化硬解；实现已在构造期释放 GIL。
  若上层仍有串行打开逻辑，用 `test/decoder_utils.py::open_many()` 并发构造。

### 4.3 出图间隔不稳定 / 落后

- **原因**：转换耗时叠加或超载。worker 使用固定到期时刻（deadline）节拍；调
  `NVIDIA_DEC_LOG=summary` 看 `pacing_skip`、`pacing_late_reset`、`loop_ms`、`conv_ms`、
  CPU；降低并发或启用稀疏解码。

### 4.4 端到端延迟高但解码 fps 正常

- **原因**：摄像头/NVR 编码缓存、GOP 或网络抖动；本日志 `local_e2e_ms` 不含应用前延迟。
  结合 `probe_nvidia_capacity.py latency` 的 OSD 测试与源侧确认。

---

## 5. 长跑、重连与内存

- 断流重连：后台线程带退避（1s 起、封顶 5s）重连，预算由 `timeout_reconnect` 推导；
  预算耗尽后抛 `RuntimeError`，上层重建解码器。
- 内存：`avcodec_receive_frame` 帧已 `av_frame_unref`；`avformat_network_init/deinit`
  已做进程级引用计数；`decode_frame`/`release` 互斥。
- 用 `test/stress_decode.py --inject-every 20` 观察长跑 RSS 是否稳定；异常时收集
  `NVIDIA_DEC_LOG=summary` 日志与 `nvidia-smi` 采样。

---

## 6. 诊断日志

- 开关：`NVIDIA_DEC_LOG=summary|frames`；输出到 `NVIDIA_DEC_LOG_FILE`（推荐）或 stderr。
- 无输出：确认环境变量在进程启动前设置；`NVIDIA_DEC_LOG=off` 时零开销。
- 字段口径与判定见 [DIAGNOSTICS.md](DIAGNOSTICS.md)，离线分析见
  `skills/decoder-log-analysis/`。

---

## 7. 设备利用率与 `nvidia-smi`

```bash
nvidia-smi --query-gpu=index,name,utilization.gpu,utilization.decoder,utilization.memory,memory.used,memory.total \
    --format=csv,noheader,nounits
```

- `utilization.decoder` 是 NVDEC 解码利用率；部分旧驱动/型号不返回该字段，
  `test/probe_nvidia_capacity.py` 会自动降级为只采样 GPU/显存。
- `index` 与 `device_id` 一致；多卡时按 `index` 归属核对每路 GPU。
- GPU 利用率含图形/计算负载，不等于 NVDEC；判断硬解瓶颈优先看 `utilization.decoder`
  与本项目的 `decoder` 日志字段（`hw`/`decoder`）。
