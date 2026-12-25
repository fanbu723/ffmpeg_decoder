# 故障排查（Troubleshooting）

本文件按「症状 → 原因 → 处理 → 验证」记录 `visionsdk-ascend` 在构建、运行、容量压测与日志
分析中会遇到的问题。

- 项目概览与快速开始：`README.md`
- 用法 / 构建 / API：`docs/USAGE.md`
- 诊断日志字段 / 判定速查：`docs/DIAGNOSTICS.md`
- 优化建议与已完成项：`docs/OPTIMIZATION.md`
- 测试报告：`docs/TEST_REPORT.md`
- 文中 RTSP 地址、账号、IP 等均为占位符。

---

## 快速索引

| 症状 | 章节 |
|---|---|
| 全部软解 / 硬解数为 0 / `decoder` 不是 `*_visionsdk` | 1.1 |
| 构建时找不到 FFmpeg 前缀或 CANN/VisionSDK DVPP 依赖 | 1.2 |
| CMake 报找不到 `acl/acl.h` / `libacl_dvpp_mpi` | 1.3 |
| 产物 `.so` 的运行依赖 | 1.4 |
| `import py_videodec` 失败 / CMake 报错 | 1.5 |
| 海康 openUrl `PLAY 500` 初始化失败 | 2.1 |
| 刷 `PPS id out of range` / `0x0` 硬解失败 | 2.2 |
| 同 device 只剩 1 路硬解 / `create vdec channel failed` | 2.3 |
| 高并发 `SETUP 500` / 再往上开失败 | 2.4 |
| EOF 少尾帧、丢包、mp4 只出部分帧 | 3.1 |
| `decode_mode=1/2` 降不了 VDEC 负载 | 3.2 |
| 稀疏模式出帧约 1fps | 3.3 |
| 低频取帧画面越来越旧 | 4.1 |
| 多路启动极慢 / 主线程饿死 | 4.2 |
| 出图间隔均值 528ms 而非 500ms | 4.3 |
| 每 ~60s 全路同时卡 1~1.7s | 4.4 |
| 48~64 路全硬解但实时积压 | 4.5 |
| 单路反复出现 2~10s 大间隔 | 4.6 |
| 结果时延 3~4s 而解码 fps 正常 | 4.7 |
| 业务「丢帧」计数上升 | 4.8 |
| 长跑内存增长 / 断流重连 / 释放卡住 | 5 |
| `ASCEND_DEC_LOG` 没输出 / 字段看不懂 | 6 |
| 探针选型 / `npu-smi` 字段对不上 | 7 |
| `慢于1.00s` 很多 / `解码耗时(取帧)` 1s 是否慢 | 8 |
| `git push` 报 `Permission denied (publickey)` | 9 |

---

## 1. 构建与运行环境

### 1.1 运行时报大量软解、硬解数为 0

- **现象**：`decoder` 为 `h264`/`hevc` 而非 `h264_visionsdk`/`h265_visionsdk`；探针显示硬解 0；
  `npu-smi` 的 `DVPP VDEC Usage Rate(%)` 为 0。
- **原因**：VisionSDK VDEC 打开失败（编码非 H264/H265、分辨率无效、设备/通道不可用、CANN 库未加载）
  后回退软解；或 `LD_LIBRARY_PATH` 缺少昇腾运行库（`libascendcl`、`libacl_dvpp_mpi`）导致硬解初始化失败。
  两个产物（`py_videodec.so`、`libvideodec-c++.so`）无昇腾运行库 RPATH，由 `LD_LIBRARY_PATH` 决定。
- **处理**：在仓库根目录执行 `source scripts/env.sh`（导出昇腾运行库与产物目录到 `LD_LIBRARY_PATH`
  / `PYTHONPATH`）；确认 `ASCEND_TOOLKIT_HOME` 指向 CANN/VisionSDK；手工配置见 [USAGE.md](USAGE.md)「运行环境」。

- **验证**：`ldd build/py_videodec.so | grep -E 'ascendcl|acl_dvpp_mpi'` 无 `not found`；
  解码日志 `decoder` 字段为 `h264_visionsdk`/`h265_visionsdk`；加 `-v` 时可见
  `VisionSDK 硬解打开失败(...)` 的具体原因。

### 1.2 构建时找不到 FFmpeg 前缀或 CANN/VisionSDK DVPP 依赖

- **现象**：CMake 报找不到 CANN/VisionSDK DVPP 依赖，或链接到非预期的 FFmpeg。
- **原因**：FFmpeg 前缀未命中而回退系统 pkg-config；或 CANN/VisionSDK 安装路径未在提示列表中。
- **处理**：`build.sh` 按 `ASCEND_FFMPEG_PREFIX` → `/app/ffmpeg-ascend` →
  `temp/ffmpeg/build/ffmpeg-ascend` 顺序查找独立 FFmpeg 前缀（未命中则使用系统 FFmpeg）；
  CANN 按 `ASCEND_TOOLKIT_HOME` / `ASCEND_HOME_PATH` / `ASCEND_HOME` 提示查找，也可显式指定：

  ```bash
  export ASCEND_TOOLKIT_HOME=/usr/local/Ascend/ascend-toolkit/latest
  ASCEND_FFMPEG_PREFIX=/path/to/ffmpeg bash build.sh py
  ```

- **验证**：构建输出 `==> 使用 FFmpeg: ...` 或 `使用系统 pkg-config FFmpeg`；CMake 输出
  `Ascend include:`/`Ascend libs:` 路径。

### 1.3 CMake 报找不到 VisionSDK/CANN DVPP 依赖

- **现象**：CMake 报 `未找到 CANN/VisionSDK DVPP 依赖（acl/acl.h、libacl_dvpp_mpi、libascendcl）`。
- **原因**：未安装 CANN/VisionSDK，或安装路径不在默认候选目录且未设置环境变量。
- **处理**：安装或加载 CANN toolkit，设置 `ASCEND_TOOLKIT_HOME`（或 `ASCEND_HOME_PATH` / `ASCEND_HOME`）
  后重新执行 `build.sh`。
- **验证**：CMake 配置输出含 `Ascend include:` 与 `Ascend libs:`，构建成功生成 `libvideodec-c++.so`。

### 1.4 两个产物 .so 的运行依赖

- **结论**：除 FFmpeg 共享库（`libavcodec` / `libavformat` / `libavutil` / `libswscale`）外，还依赖
  昇腾运行库 `libascendcl.so`、`libacl_dvpp_mpi.so`。
- **处理**：`py_videodec.so` 与 `libvideodec-c++.so` 必须同目录；运行前执行
  `source scripts/env.sh`（`LD_LIBRARY_PATH` 会含产物目录、`$ASCEND_TOOLKIT_HOME/lib64`、
  `$ASCEND_TOOLKIT_HOME/runtime/lib64`，若使用独立 FFmpeg 前缀还含其 `lib`）。
- **验证**：`ldd build/py_videodec.so` 无 `not found`；
  `PYTHONPATH=$PWD/build python3 -c 'import py_videodec'` 成功。

### 1.5 Python 导入失败或 CMake 报错

- **现象**：`ModuleNotFoundError: py_videodec`；测试脚本找不到模块；CMake 报
  `std::make_unique` 不支持；或生成带 ABI 后缀的 `.so`。
- **原因**：`PYTHONPATH` 未含 `build/`；C++ 标准过低；pybind11 默认产物带 ABI 后缀。
- **处理**：`source scripts/env.sh`（会把 `build/` 加入 `PYTHONPATH`）；用当前
  `CMakeLists.txt`（C++14）与 `build.sh`；产物名固定为 `build/py_videodec.so`、
  `build/libvideodec-c++.so`。
- **验证**：`bash build.sh cli`、`bash build.sh py` 均成功并列出产物。

---

## 2. 串流打不开 / 初始化失败

### 2.1 海康 openUrl 单轨 `PLAY 500`

- **现象**：初始化失败，网关返回 `PLAY 500`，`InitRtspClientInstance failed, errCode=1`。
- **原因**：海康 openUrl 网关要求 SDP 所有轨都 SETUP 完才放行；只允许视频轨会 500。
- **处理**：打开 RTSP 时不设置 `allowed_media_types`（由 FFmpeg 默认建立全部轨）。
- **验证**：同一 openUrl 可成功 PLAY 并出帧。

### 2.2 RTSP 探测报错与 `0x0` 硬解失败

- **现象**：`avformat_find_stream_info` 阶段刷 `PPS id out of range: 0` / `cabac decode` /
  `error while decoding MB`；或跳过探测后硬解因宽高 `0x0`（`Invalid argument`）打开失败。
- **原因**：探测会用软解解开若干包推断流信息，起始包参数集不全时刷错；
  但海康 SDP 可能不带 width/height，跳过探测后 VisionSDK VDEC 因宽高 0x0 打不开。
- **处理**（条件跳过）：
  - RTSP 且 SDP 已解析出宽高 → 跳过 `find_stream_info`；
  - RTSP 但宽高为 0 → 仍执行 `find_stream_info`；
  - 本地文件 / 其他输入 → 始终探测。
- **注意**：`PPS id out of range: 0` 也可能来自源端码流；若 `decoder=h265_visionsdk` 且正常
  出帧，不必当成本端故障。

### 2.3 同 device 多路硬解失败与 `channel_id`

- **现象**：同 device 第 2 路起硬解创建失败（`vdec create_chn failed`），或日志提示
  `Vdec channel N 被占用，自动使用空闲通道 M`；表现为“每 device 少量路硬解”。
- **原因**：
  1. 显式指定的 `channel_id` 已被占用（VisionSDK 实现会自动向后寻找空闲通道，全部占用才失败）；
  2. 高并发初始化时 VDEC 通道瞬时不足，旧逻辑一次失败即回退；
  3. 被强杀的进程会泄漏低位 channel（0/1/2），导致恒定少几路硬解。
- **处理**：同 device 每路显式分配唯一 `channel_id`（0..N-1）或交由自动分配；测试用 `--channel-base 100`
  避开泄漏低位；创建失败带退避重试后再回退；必要时重启驱动清理泄漏。
- **验证**：探针输出每 device `hw/sw` 分布；`--channel-base 100` 后 0 回退。

### 2.4 源端 RTSP 会话上限

- **现象**：继续加路时出现 `SETUP 500` / `InitRtspClientInstance failed`。
- **原因**：源端（NVR/摄像头）并发会话上限，非解码器容量。实测：16 源混合约 36–38、
  单 NVR 约 58、两 NVR 混合约 77。
- **处理**：以源并发数为约束评估；纯 NPU 上限需本地高并发重推流；阶梯测试观察错误数拐点。

---

## 3. 出帧异常

### 3.1 出帧不完整（尾帧丢失 / 丢包 / mp4 包序）

- **现象**：EOF 时 VDEC 出 49 帧、应用解出 0 帧；快速读文件每几十帧丢 1 帧；
  本地 mp4（带 B 帧）50 帧只出 20 帧；`only_key_frame=1` 取不到帧。
- **原因与处理**：
  - EOF 尾帧滞留：EOF 置 `draining` + `send_packet(nullptr)`，逐帧排空到 `AVERROR_EOF`，
    `EAGAIN` 用 `flush_pending_` 重试；
  - 送包 `EAGAIN` 丢包：保留 `pkt_pending_`，先 `receive` 腾空再重试同一包；
  - 本地文件错序：`AVFMT_FLAG_NOBUFFER` 只对 RTSP 设置，本地文件不设；
  - 关键帧恒空：VisionSDK VDEC 路径不设 `AVFrame.key_frame`，用核心维护的 `last_packet_key()`。
- **验证**：50 帧样本 50/50；250 帧快速全解 250/250；稀疏 `tail0=5`、`tail5=30`。

### 3.2 硬解忽略 `skip_frame`（`decode_mode` 对硬解无效）

- **现象**：`decode_mode=1`（I/P）或单靠 `skip_frame` 负载不变，与 `decode_mode=0` 等价。
- **原因**：VisionSDK VDEC 固定 IPB 模式，不读取 `avctx->skip_frame`，也不区分 `decode_mode`。
- **处理**：`decode_mode=2` / `--keyframe-only` 走**解复用层稀疏解码**：只放行
  “关键帧 + 其后 `sparse_tail` 个 P 帧”，`sparse_tail<0` 按
  `N=ceil(target_fps×GOP)+1` 自动估算。`decode_mode=1` 与 `0` 在硬解等价。
- **验证**：250 帧样本：全解 250 → `tail0=5` / `tail5=30`，单路负载约 1/8。

### 3.3 稀疏模式出帧率低于 `target_fps`

- **现象**：`decode_mode=2`、`target_fps=2`、GOP≈1s 时只有约 1fps。
- **原因**：稀疏帧按 GOP 突发到达，worker 固定最小间隔限速会把同一突发的第 2/3 帧砍掉。
- **处理**：稀疏模式关闭 worker 限速（`worker_max_fps_=0`），由稀疏自然帧率输出。
- **验证**：单路/多路平均 fps 2.7–3.2（≥ target）。

---

## 4. 延迟 / 出图间隔 / 卡顿

### 4.1 低频取帧画面滞后（延迟爬升）

- **现象**：`target_fps=2` 等低频取帧时画面越拉越旧（可到 10s+），流服务端报
  `reader is too slow`。
- **原因**：① `decode_frame()` 顺序读 socket 积压旧帧；② 后台全速把 1080p 逐帧转 BGR
  打满 CPU，吞吐 < 源帧率。
- **处理**：后台解码线程全速 `read_frame` 消费 socket 并把最新帧写入槽，`decode_frame()`
  返回最新帧（等帧释放 GIL）；转换/写槽按 `worker_max_fps_`（= `target_fps`，或
  `PY_VIDEODEC_WORKER_FPS`）限速，落后有界（≤1/worker_max_fps_）。
- **注意**：`decode_frame()` 返回“最新帧”，低频调用天然去重；逐帧处理需提高调用频率。

### 4.2 多路并发构造慢或主线程饿死

- **现象**：几十路同时启动极慢，主线程被饿死。
- **原因**：构造期 `avformat_open_input` / `avcodec_open2` 持 GIL 串行排队。
- **处理**：构造函数 `py::gil_scoped_release`；`decode_frame()` 等帧释放 GIL；
  批量开流用 `test/decoder_utils.py::open_many()`。
- **验证**：60 路软解 150s：60/60 出帧、0 错误、126 次重建，RSS 350~385MB 稳定。

### 4.3 出图间隔均值偏大（deadline pacing）

- **现象**：46 路 `target_fps=2`（期望 500ms）产出间隔均值约 522–528ms。
- **原因**：旧限速以 `last_convert_at = now` 从上次转换开始累计，
  转换耗时与取帧量化被逐帧叠加。
- **处理**：改为固定到期时刻 `next_due` 按 `1/fps` 步进；首个发布帧对齐到期时刻；
  落后超过一周期重新对齐（置 `pacing_late_reset`），不连发补帧。
- **验证**：真实 RTSP 1080p25、`target_fps=2` 稳态均值 522.5 → 500.7ms（38 间隔，>600ms=0）。

### 4.4 每 ~60s 全路同步停顿（npu-smi 阻塞）

- **现象**：46 路 `decoderFps=2` 时每 63s 左右出现一次全路**同一秒**的 1.0~1.7s 尖峰，
  其余时间各相机平均间隔正常（约 0.52s）。
- **原因**：设备遥测（MQTT type=1）定时任务每 `interval: 60s` 同步执行
  `subprocess.run(["npu-smi", "info"])`（实测 0.8~10s），采集期间整机跨路停顿；
  60s + ~3s 采集 ≈ 63s 周期，停顿落在遥测发布前 1~3s。
- **处理**：不要在主路径/定时线程同步跑 `npu-smi`。把采集放后台 daemon 线程 +
  缓存/TTL（默认 300s）+ 在途互斥 + 失败冷却，调用方只读缓存（业务仓 `nofar-ai-box`
  的 `get_huawei_gpu_info()` 已按此实现）。
- **验证**：临时调大 `interval`（如 300s）看“同秒 >1.0s 预警”是否随周期拉长；
  或用 `ASCEND_DEC_LOG=summary` 观察 `pacing_late_reset` / `pkt_drift_ms`。
- **识别**：多路**同一秒**同时越限 = 进程/设备级全局事件；
  单路独立越限 = 流/源端问题（见 4.6）。

### 4.5 高路数实时积压（主机 CPU/D2H 瓶颈）

- **现象**：`target_fps=2`、`decode_mode=0` 升到 48~64 路时，全部开流且全部硬解，
  但出帧 fps 下降、`pkt_drift` 持续增大；VDEC 利用率仅 6~8%。
- **实测**（310P3 双芯片）：

  | 路数 | 开流/硬解 | pkt/decoded fps | decoded_media_rate | pkt_drift 中位 | CPU | VDEC |
  |---|---|---|---|---|---|---|
  | 8~40 | N/N 全硬解 | 25/25 | 1.000 | ~0 | 95→424% | 1→6% |
  | 48 | 48/48 | 23.9 | 0.960 | 1060ms | 666% | 8/7% |
  | 56 | 56/56 | 19.0 | 0.785 | 8163ms | 717% | 7/6% |
  | 64 | 64/64 | 16.8 | 0.670 | 7951ms | 765% | 7/6% |

- **判定**：`demux_wait` p95 明显下降（60ms → 0.2ms，socket 已积压）、
  `pkt_fps` 与 `decoded_fps` 同步下降、`decoded_media_rate < 1`、`pkt_drift` 持续增长，
  且 VDEC 利用率不高 → 瓶颈在主机 CPU / D2H / 全解接收路径，不是 VDEC 或源端。
- **结论**：能出帧上限 64 路；“不积压（实时）”上限约 **40 路**（48 临界）。
- **处理**：降 `target_fps`；用稀疏 `decode_mode=2`；拆进程/多卡。
  注意每实例 `release` 约 3s，容量测试需计入 teardown 时间。

### 4.6 单路持续大间隔（单流问题）

- **现象**：个别相机持续异常（例：平均间隔 0.676s、超 2s 共 23 次、最大 10.03s）。
- **原因**：该路源流/链路问题，非全局资源。判据：其余各路平均间隔稳定在目标附近，
  异常不呈“多路同秒”。
- **处理**：单独排查该相机/NVR 会话；给该路加 `ASCEND_DEC_LOG=frames`，看
  `demux_wait_ms`/`pkt_iat_ms`（网络/源端）还是 `conv_ms`（本地）偏高。

### 4.7 结果时延大不等于解码慢

- **现象**：业务端到端结果时延 3~4s，但解码 fps 正常、无明显出图大间隔。
- **原因**：延迟在推理侧。现场 `target_fps=1` 时解码平均间隔 1.027s（目标 1.0s），
  而链路为：解码→入队 413~740ms、入队→开推 20~1176ms、批推理 0.17~3s、
  结果处理总时延 3.3~4.1s。
- **处理**：查模型队列等待、批大小与调度丢包。

### 4.8 业务侧「丢帧」不是解码丢包

- **现象**：业务统计 `丢帧` 上升，被误认为解码丢包。
- **原因**：调度侧判断帧陈旧即丢弃：
  `now - frame_data.timestamp >= frame_timeout`，其中
  `frame_timeout = 1/target_fps + frame_timeout_buffer_seconds(默认 2.0)` ≈ 3s。
  反映上游出帧慢或下游调度积压，不是 VDEC 丢包。
- **处理**：结合出图间隔与推理队列指标定位；单路丢帧看该路源流（4.6）。

---

## 5. 长期运行：内存与资源

### 5.1 断流重连 / 内存 / 崩溃

- 帧引用未 `av_frame_unref` 会泄漏：收帧后必须释放。
- 重连耗尽后 `ifmt_` 为空会空指针崩溃：改为走带退避重连，耗尽抛异常。
- `decode_frame`/`release` 并发释放崩溃：加互斥锁；`avformat_network_init/deinit`
  多实例引用计数。
- 重连需有退避（1s 起、封顶 5s）；FFmpeg 日志默认只保留 ERROR，避免多路刷屏。
- **验证**：60 路软解 150s：0 错误、RSS 350~385MB；2000 帧 RSS 平稳；
  50~60 次构造/释放 RSS 仅 +0.5~2MB。

### 5.2 RSS 轻微上漂与释放耗时

- **现象**：长跑 RSS 约 0.2MB/s 上漂；容量测试每级释放后 RSS 基线递增。
- **原因**：glibc malloc arena 缓存；`release()` 约 3s/实例。
- **处理**：2h soak 观察是否收敛；容量测试计入 teardown；优雅 `release()`
  而非 `kill -9`（避免泄漏 VDEC channel，见 2.3）。

### 5.3 `Decode sem_timewait = -1`（释放超时）

- **现象**：同进程多实例复用同一 `channel_id` 时，`release()` 偶发等 `eos_sema` 超时。
- **处理**：多路显式分配互不相同的 `channel_id` 或交由自动分配；优雅 `release()` 而非 `kill -9`。

---

## 6. 诊断日志 `ASCEND_DEC_LOG`

### 6.1 开了 `ASCEND_DEC_LOG` 但没输出

- **排查**：
  1. 变量名应为 `ASCEND_DEC_LOG`（不是 `SOPHON_DEC_LOG`）；
  2. `ASCEND_DEC_LOG_FILE` 的父目录必须已存在；`fopen` 失败会静默回退 stderr；
  3. 运行的 `.so` 须为本分支构建产物（旧 `.so` 不认识该变量）。
- **处理 / 验证**：

  ```bash
  mkdir -p ./logs
  export ASCEND_DEC_LOG=summary
  export ASCEND_DEC_LOG_FILE=./logs/dec.jsonl
  export ASCEND_DEC_LOG_INTERVAL=2
  # 跑一段后：
  grep -c '"kind":"summary"' ./logs/dec.jsonl   # 应 > 0
  ```

### 6.2 字段口径与离线分析

完整字段列表与判读见 `docs/DIAGNOSTICS.md`；下面只列排查常用项。

- `pacing_skip` 高：worker 按 `target_fps` 限速跳过（正常限速）。
- `pacing_late_reset`：落后超过一个周期后重新对齐（如全局停顿）。
- `pkt_drift_ms`：包媒体时间落后量（锚点公式，epoch 重置；`-1` = 非直播）。
- `decoded_media_rate`：`(dec_max_pts − anchor) / wall_elapsed`，1.0 = 不落后；
  非窗口累计，锚点 >1s 后才输出。
- `inflight`：近似“已送解码未收帧”，昇腾异步 VDEC 正常约 1~2，以稳态为准。
- 离线分析：

  ```bash
  python3 skills/decoder-log-analysis/scripts/analyze_decoder_log.py \
    ./logs/dec.jsonl [--app-log /path/app.log] [--focus-camera 593] -o report.md
  ```

---

## 7. 容量 / 延迟探针使用

### 7.1 选型与容量命令

- `test/probe_ascend_capacity.py`（推荐）：`info`（码流信息）、`latency`（OSD OCR
  端到端延迟）、`capacity`（并发阶梯）、`latency-frames`（对截图目录补 OCR）。
  依赖 Python 标准库 + `numpy`/`py_videodec`；`info` 需 `ffprobe`（自动查找）；
  `latency` 的 OCR 需 `cv2` + `rapidocr_onnxruntime`（`--no-ocr` 可跳过）。
- `test/probe_hw_concurrency.py`：硬解通道并发/阶梯保持，`--url` 支持单个 URL 或
  URL 清单文件，`--ladder` 透传 `--decode-mode`，含 `--watch`/`--watch-all`。
- 容量示例（`target_fps=2 + decode_mode=0`，URL 清单、双芯片）：

  ```bash
  python3 test/probe_ascend_capacity.py capacity \
    --urls ./urls.txt --devices 0,1 \
    --channels 8,16,24,32,40,48,56,64 \
    --target-fps 2 --decode-mode 0 --sparse-tail -1 \
    --warmup 5 --duration 30 --min-fps 1.8 \
    --json /tmp/cap_fps2_decode0.json
  ```

- **口径**：同时看 `硬解数 == 开流数`、每路 fps ≥ `--min-fps` 与
  `decoded_media_rate`/`pkt_drift` 是否积压（fps 达标不代表实时，见 4.5）。

### 7.2 `npu-smi` 的 `device_id` 映射

- `npu-smi -i` 参数是 **NPU ID**（如 32768），不是 CANN `device_id`（0/1/2）；
  `AICore(%)` 不反映解码负载。
- **处理**：`npu-smi info -m` 建立 `device_id → (NPU ID, Chip ID)` 映射，再读
  `DVPP VDEC Usage Rate(%)`；`probe_ascend_capacity.py` 已内置该映射。
- 芯片映射：`device 0/1` = Atlas 300I Duo（单卡 2 芯），`device 2` = Atlas 300V（单芯）。

### 7.3 探针统计被泄漏通道污染

- **现象**：某 device 恒定少几路硬解，看似芯片差异。
- **处理**：用 `--channel-base 100` 复测；恢复全硬解即为泄漏低位 channel（见 2.3）。

---

## 8. 统计口径与常见误读

### 8.1 「慢于 1.00s」很多，是不是卡顿？

- 口径：期望间隔 = `1 / decoder_fps`；`slow=1.2×`、`warn=2×`、`alarm=4×`；
  「慢于 1.00s」是**严格大于**计数。
- 实测（`target_fps=1`）平均间隔 1.027s 时，超 1.2s 仅 3~5%，超 2s = 0。
- 结论：该计数高 ≠ 卡顿，看 `超1.20s` 与均值偏移。

### 8.2 「解码耗时(取帧)」1s / 0.5s 是否慢？

- 这是 `decode_frame()` 阻塞等下一帧的时长，受 `target_fps` 限速支配：
  `target_fps=1` 约 1030ms、`target_fps=2` 约 526ms 均属预期等待。
- 判断缓慢看 `conv_ms`/`loop_ms`、`pacing_skip`、CPU、`demux_wait`。

### 8.3 「丢帧」是解码丢包吗？

不是，见 4.8。

### 8.4 判定速查

| 指标组合 | 结论 |
|---|---|
| `demux_wait` 尖峰 / `pkt_iat` p95 大 / `pkt_gap` 多，`inflight` 稳、VDEC 空闲 | 网络/源端 |
| `demux_wait` 低、`dec_drift` 涨、`decoded_media_rate < 1`、`inflight` 升、VDEC 接近 100% | 硬件解码来不及 |
| `conv_ms`/`loop_ms` 高、CPU 高、VDEC 低 | 本地转换/worker 瓶颈 |
| `consumer_seq_gap_max > 1` 持续、`slot_age_ms` 小 | 消费端慢但最新帧语义已吸收 |
| `slot_age_ms` 高 | 查 worker 发布频率、`target_fps`、调度/锁 |
| `hw=false`（`decoder=h264|hevc`） | 回退软解（见 1.1） |

---

## 9. Git 凭据

- **现象**：`git push` / `git fetch` 报

  ```text
  git@github.com: Permission denied (publickey).
  fatal: 无法读取远程仓库。
  ```

- **原因**：当前 shell 没有可用的 SSH 私钥或 agent 未加载，或仓库未授权该 key。
- **处理**：`ssh -T git@github.com` 验证身份；必要时 `ssh-add` 加载 key / 配置
  `~/.ssh/config`；或在 GitHub 添加 deploy key；先 `git ls-remote origin` 试探连通，
  再 `git push origin <branch>`。
