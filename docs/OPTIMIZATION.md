# 优化建议

本文件基于当前仓库状态登记可追溯、可验收的优化项；不在此文件内执行重构。
已完成项保留在「已完成 / 已否决」中，便于回归对照。

## 现状快照

- 最后更新：2026-12-26
- 分析范围：`visionsdk-ascend` 分支全量（`src/`、`include/`、`test/`、`skills/`、`docs/`、`scripts/`、`build.sh`、`CMakeLists.txt`）
- 结构说明：`docs/ARCHITECTURE.md`「项目结构」（README 只保留概览、快速开始与文档导航）
- 基线命令与结果：
  - `bash build.sh all`：通过（CLI / `libvideodec-c++.so` / `py_videodec.so`；硬解为 `h264_visionsdk`/`h265_visionsdk`）
  - `SAMPLE_MP4=temp/test_1080p25_30s.mp4 python3 -m pytest test/test_decoder_smoke.py -q`：2 passed（auto 硬解 + `--sw` 软解均 750 帧）
  - `python3 -m pytest skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py -q`：2 passed
  - `source scripts/env.sh && ldd build/py_videodec.so | grep -c "not found"`：0
  - 吞吐基线（VisionSDK `h265_visionsdk`，0/1 双芯，64 路同步 5s 窗口，pinned D2H）：1080p **6587.7 fps / 20.49 GB/s**；16 路同口径 **6330.4 fps / 19.69 GB/s**
  - 优化后对比：同一 64 路 0/1 场景，`--no-pinned` pageable 为 **995.3 fps / 3.10 GB/s**，pinned 为 **6587.7 fps / 20.49 GB/s**（6.6×，基线 1034 fps 的 6.4×）
  - resize 基准（16 路 0/1，3s 窗口）：1080p 原生 **6330.4 fps / 19.69 GB/s**；1280x720 **7927.7 fps / 10.96 GB/s**（1.38MB/帧）；640x360 **8196.0 fps / 2.83 GB/s**（0.35MB/帧）
  - 设备侧 JPEG（16 路 0/1，3s 窗口，`--device-jpeg --jpeg-quality 90`）：**3320.4 fps / 0.42 GB/s**，平均 **126134 B/帧**（相对 3.11MB 约 **24.7×** 回传下降）
  - 跨卡基准（64 路 1080p，5s 窗口）：0/1 同卡 **6587.7 fps / 20.49 GB/s**；0/2 跨卡 **9247.9 fps / 28.76 GB/s**（约 1.40×）
  - 通道创建探测：`test/probe_vdec_channels.py --devices 0,1 --channels 256` 结果 dev0 **256/256**，dev1 **250/256**（`SYS_NOT_READY` 残留通道 7/13/14/33/37/51，非芯片上限）
  - `python3 -m pytest skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py -q`：2 passed
  - `python3 -m py_compile test/bench_vision_sdk_throughput.py test/probe_vdec_channels.py test/probe_ascend_capacity.py test/probe_hw_concurrency.py test/decoder_utils.py test/capacity_modes.py test/test_decoder_smoke.py`：通过
  - `git diff --check`：通过
  - 诊断日志轮转/并发校验：`ASCEND_DEC_LOG_MAX_MB=0.001` 生成 `.1` 且两份 JSON 合法；4 进程并发写同一文件 224 行全部可解析；CLI/Python 线程级 CPU 字段有值
- 已知约束与风险：
  - 无 CI；`test/test_decoder_smoke.py` 为可选本地样本（`SAMPLE_MP4`）冒烟用例，其余 `test/` 为手动 CLI 脚本。
  - 运行需 `LD_LIBRARY_PATH` 包含昇腾运行库（`libascendcl`、`libacl_dvpp_mpi`；可用 `source scripts/env.sh` 初始化），否则硬解初始化失败回退软解。
  - 容量上限受源端 RTSP 会话数影响（见 `docs/TEST_REPORT.md`）。
  - Host 回传瓶颈已通过 pinned host buffer + 单次连续 D2H 缓解；1080p 64 路有效回传约 20.5 GB/s，仍受 0/1 同卡共享链路上限约束（跨卡 0/2 可再提升约 1.4×）。
  - 设备侧 JPEGE 输出为 limited-range YUV 编码，相比 FFmpeg swscale→MJPEG 路径存在全范围/有限范围差异（PSNR 约 19.6~24dB，抽帧目视一致）；追求逐像素一致或全范围输出时暂用默认 host JPEG 路径。
  - 310P3 0/1 两颗芯片位于同一张 Atlas 300I Duo 卡（Bus-Id `0000:81:00.0`），设备 2 位于另一张卡（`0000:84:00.0`）；0/1 共享回传链路。
  - 310P3 每芯片 256 个 `channel_id`（0..255，与 JPEGD 共用）；当前 dev1 存在少量 `SYS_NOT_READY` 残留通道（7/13/14/33/37/51），自动找空闲通道会跳过并继续查找。
  - `decode_mode=1/2` 的 VDEC 侧参数固定为 IPB（与 VisionSDK 参考实现一致），稀疏降载在解复用层实现。
  - 设备侧 JPEG 需要每个硬解实例额外占用一个 VENC channel；默认关闭，CLI 用 `--device-jpeg` 开启，初始化失败自动回退 host NV12 路径。
  - 多路硬解/软解共存时，`target_fps>0` 的低频选帧仅在硬解路径生效（软解仍由 worker pacing 限速）。
  - `build/`、`temp/`、`logs/`、`.cache/`、`.zed/` 已忽略；`temp/rtsp_url` 含凭据，不入库。
  - 构建依赖系统 FFmpeg libav*（pkg-config）；硬解依赖预装的 CANN/VisionSDK（当前 8.3.RC1，libacl_dvpp_mpi + libascendcl）。

## 优化项

### OPT-001 为解码核心补可自动化的本地样本冒烟测试

- 状态：`done`
- 优先级：P1
- 类别：测试与验证
- 证据：`test/` 下 5 个脚本均为手动 CLI（`grep -ln "pytest\|unittest" test/*.py` 无命中）；
  唯一自动化测试是 `skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py`；
  出帧完整性（EOF 尾帧 / EAGAIN / mp4 包序）目前靠手工命令与本地样本验证
  （见 `docs/TROUBLESHOOTING.md` 3.1）。
- 问题与影响：解码核心回归需要人工执行且依赖本地样本，缺陷不易在提交前发现。
- 建议：新增 `test/test_decoder_smoke.py`，用 `build/ascend_decoder` 对给定 mp4
  （环境变量 `SAMPLE_MP4`）跑全解/软解，断言输出帧数与 `ffprobe -count_frames` 一致；
  未提供样本时 `pytest.skip()` 并说明原因。
- 验收标准与验证命令：`SAMPLE_MP4=/path/sample.mp4 python3 -m pytest test/test_decoder_smoke.py -q`
  通过；未设 `SAMPLE_MP4` 时输出 skip 且退出码 0。
- 完成结果：新增 `test/test_decoder_smoke.py`（`--sw` / 默认 auto 两组；缺 `SAMPLE_MP4`、未构建 CLI 或找不到 `ffprobe` 时 skip）；50 帧 h264 mp4 全解两组均通过，未设 `SAMPLE_MP4` 时 2 skipped。
- 风险与回滚：仅新增测试文件，不改产物；删除文件即可回滚。
- 涉及路径：`test/`
- 发现日期：2026-12-22

### OPT-002 修正 `probe_ascend_capacity.py` 的文档与默认路径漂移

- 状态：`done`
- 优先级：P2
- 类别：文档同步
- 证据：文件头 docstring 列有 `4) all — info + latency + capacity`，但 `main()` 仅注册
  `info` / `latency` / `capacity` / `latency-frames`（`test/probe_ascend_capacity.py:5-13`、`611-665`）；
  默认 `--urls` 为 `temp/rtsp_urls`（`test/probe_ascend_capacity.py:262`、`617`），
  本地实际文件为 `temp/rtsp_url`（单数）；文件头还称 `decode_mode=2` 是“本项目生产用法”
  （`test/probe_ascend_capacity.py:14-16`），与现场 `decode_mode=0` 参数（`docs/TEST_REPORT.md` §5.2）不一致。
- 问题与影响：使用者按文档找不到 `all` 子命令、默认路径指向不存在的文件，并可能误判生产参数口径。
- 建议：移除或实现 `all` 子命令；统一默认 URL 清单名（或改为必填并在缺失时给出明确报错）；
  同步 docstring 中的生产 `decode_mode` 描述。
- 验收标准与验证命令：`python3 test/probe_ascend_capacity.py --help` 与文件头示例一致；
  `python3 test/probe_ascend_capacity.py capacity --help` 可运行；
  `grep -rn "temp/rtsp_urls" test/probe_ascend_capacity.py docs/USAGE.md` 无命中；
  `grep -n "生产用法" test/probe_ascend_capacity.py` 无与现场口径冲突的表述。
- 完成结果：移除未实现的 `all` 描述；默认清单统一为 `temp/rtsp_url`，缺失时报错提示 `--urls`/`--url`；docstring 明确“现场生产参数为 `decode_mode=0`，脚本默认 `decode_mode=2` 用于降载测量”。
- 风险与回滚：仅文档/默认值调整，改动行级可回滚。
- 涉及路径：`test/probe_ascend_capacity.py`、`docs/USAGE.md`
- 发现日期：2026-12-22

### OPT-003 统一测试/探针脚本的 `build/` 导入路径

- 状态：`done`
- 优先级：P2
- 类别：入口与脚本
- 证据：`test/capacity_modes.py:32-36`、`test/probe_hw_concurrency.py:55-61`、
  `test/repro_py_videodec_ascend.py:61-62`、`test/stress_decode.py:41-42` 都把 `build/`
  加入 `sys.path`；`test/probe_ascend_capacity.py` 只加入自身目录（`:56`），
  在 `import_decoder()` 直接 `import py_videodec`（`:289`）。
- 问题与影响：仓库根目录直接运行 `probe_ascend_capacity.py` 会因为找不到 `py_videodec`
  失败，必须额外设置 `PYTHONPATH=$PWD/build`，与其他脚本不一致。
- 建议：在 `probe_ascend_capacity.py` 的导入处按其他脚本同样的方式加入
  `build/` 与仓库根目录。
- 验收标准与验证命令：`cd <repo> && env -u PYTHONPATH python3 -c "import sys; sys.path.insert(0,'test'); import probe_ascend_capacity as p; p.import_decoder()"` 能成功导入；
  四个脚本的 `--help` 均可运行。
- 完成结果：`probe_ascend_capacity.py` 启动时按其他脚本同样方式加入 `build/`、仓库根与自身目录；`source scripts/env.sh` 后以 `env -u PYTHONPATH` 导入 `p.import_decoder()` 通过。
- 风险与回滚：仅导入路径，低风险；单文件可回滚。
- 涉及路径：`test/probe_ascend_capacity.py`
- 发现日期：2026-12-22

### OPT-004 统一运行环境设置，减少重复的 `LD_LIBRARY_PATH` 说明

- 状态：`done`
- 优先级：P2
- 类别：入口与脚本
- 证据：同一组环境变量在 `docs/USAGE.md`（运行环境）、`docs/TROUBLESHOOTING.md` 1.1、
  `docs/TEST_REPORT.md` §5 多处重复；漏配时表现为全软解
  （`docs/TROUBLESHOOTING.md` 1.1）。
- 问题与影响：环境配置重复且易漂移，是现场 “硬解数为 0” 的主要诱因。
- 建议：新增 `scripts/env.sh`，按 `ASCEND_TOOLKIT_HOME` 检测并导出
  `LD_LIBRARY_PATH`、`PYTHONPATH`；文档引用该脚本，保留一处完整命令。
- 验收标准与验证命令：`source scripts/env.sh && ldd build/py_videodec.so | grep -c "not found"` 输出 0；
  `docs/` 与 README 中完整命令只保留一处（其余为链接）。
- 完成结果：新增 `scripts/env.sh`（结合 `ASCEND_TOOLKIT_HOME` 导出 `LD_LIBRARY_PATH`/`PYTHONPATH`）；`source scripts/env.sh && ldd build/py_videodec.so | grep -c "not found"` 输出 0；USAGE 保留一处完整手工命令，TROUBLESHOOTING 与脚本 docstring 改为引用该脚本。
- 风险与回滚：纯新增脚本，不影响构建/运行；可删除。
- 涉及路径：`scripts/env.sh`（新增）、`docs/USAGE.md`、`docs/TROUBLESHOOTING.md`
- 发现日期：2026-12-22

### OPT-005 处理 `Decode sem_timewait = -1` 同 channel 释放超时

- 状态：`done`
- 优先级：P2
- 类别：性能（可靠性）
- 证据：`docs/TROUBLESHOOTING.md` 5.3：同进程多实例复用同一 `channel_id` 时，
  `release()` 偶发等 `eos_sema` 超时并打印 `Decode sem_timewait = -1`；
  `src/decoder.cpp` 中无对应 drain/超时处理。
- 问题与影响：多路默认 channel 场景下释放可能卡顿；目前仅靠“每路唯一 `channel_id`”规避。
- 建议：`release()` 前先 drain/flush（或在关闭前等待 inflight 归零）并设置释放超时上限；
  或在 py 绑定默认拒绝/告警重复 channel。
- 验收标准与验证命令：同一 device 连续创建/释放 20 次（默认 channel）无 `Decode sem_timewait` 日志
  且释放耗时可控；`bash build.sh cli`、`bash build.sh py` 通过。
- 完成结果：当前 VisionSDK 实现中 `create_channel()` 对占用通道自动向后查找空闲通道，`close()` 先停 worker/清队列再停收流/销毁通道；实测同 device 20 次顺序创建/释放（默认 channel 与固定 `channel_id=5`）及 2 路并发同 `channel_id=5` 均无 `Decode sem_timewait`，单次创建+取帧+释放耗时 0.06~0.25s，释放耗时 < 2s；新增回归用例 `test/test_channel_release.py`（需 `SAMPLE_MP4`，未硬解时 skip）。
- 风险与回滚：涉及关闭路径，需实机回归；未改动关闭逻辑，仅补回归用例与文档。
- 涉及路径：`test/test_channel_release.py`（新增）、`docs/TROUBLESHOOTING.md`
- 发现日期：2026-12-22

### OPT-006 明确两个容量探针的定位并消除说明重叠

- 状态：`done`
- 优先级：P2
- 类别：文档同步
- 证据：`test/probe_hw_concurrency.py`（`--ladder`/`--watch-all`/`--url` 文件）与
  `test/probe_ascend_capacity.py`（`capacity`/`latency`/`latency-frames`）都提供并发阶梯能力，
  `docs/USAGE.md`「测试 / 压测脚本」两节分别描述，未说明各自适用场景。
- 问题与影响：使用者难以判断该用哪个探针，参数口径不同易混用。
- 建议：在 `docs/USAGE.md` 与两个脚本 docstring 各加一句定位说明：
  `probe_hw_concurrency.py` 用于硬解通道/channel_id 并发验证；
  `probe_ascend_capacity.py` 用于容量/延迟/内存/设备利用率综合测量。
- 验收标准与验证命令：两脚本 `--help` 与 `docs/USAGE.md` 描述一致；无互相矛盾的参数说明。
- 完成结果：`docs/USAGE.md` 与两脚本 docstring 各补充定位句：`probe_hw_concurrency.py` 用于硬解通道 / `channel_id` 并发验证；`probe_ascend_capacity.py` 用于容量 / 延迟 / 内存 / 设备利用率综合测量。
- 风险与回滚：文档改动，低风险。
- 涉及路径：`docs/USAGE.md`、`test/probe_hw_concurrency.py`、`test/probe_ascend_capacity.py`
- 发现日期：2026-12-22

### OPT-008 移除旧 FFmpeg-Ascend 定制前缀依赖，统一使用系统 FFmpeg

- 状态：`done`
- 优先级：P2
- 类别：构建 / 依赖清理
- 证据：旧 `ascend-ffmpeg` 阶段遗留的 `ASCEND_FFMPEG_PREFIX` / `FFMPEG_ASCEND` / `/app/ffmpeg-ascend` / `temp/ffmpeg/build/ffmpeg-ascend` 查找逻辑分布在 `build.sh`、`scripts/env.sh`、`test/bench_vision_sdk_throughput.py`、`test/probe_ascend_capacity.py` 与多份文档；当前实现仅使用标准 FFmpeg libav* API，未引用定制 `h264_ascend`/`h265_ascend`。
- 问题与影响：新项目仍依赖旧 FFmpeg 定制构建/前缀，构建与部署易受本地 `temp/ffmpeg` 残留影响，增加维护成本。
- 建议：删除旧前缀查找与文档/测试中的 `ffmpeg-ascend` 引用，统一使用系统 `pkg-config` FFmpeg；清理本地旧构建残留。
- 验收标准与验证命令：清空 `PKG_CONFIG_PATH` 后 `bash build.sh all` 通过；`source scripts/env.sh && ldd build/py_videodec.so | grep -c "not found"` 输出 0；`build/` 与 `compile_commands.json` 无 `temp/ffmpeg` 引用。
- 完成结果：移除 `build.sh` 的 `resolve_ffmpeg`、`scripts/env.sh` 的 `FFMPEG_ASCEND` 检测及测试脚本中的 `ffmpeg-ascend` 候选路径；同步 README/docs 与旧平台措辞；删除本地 `temp/ffmpeg`、`temp/upstream` 与旧构建缓存。
- 风险与回滚：依赖系统 FFmpeg 开发库；若目标环境无系统 FFmpeg，需通过 `PKG_CONFIG_PATH` 指定。回滚可恢复旧 `resolve_ffmpeg` 逻辑。
- 涉及路径：`build.sh`、`scripts/env.sh`、`test/`、`docs/`、`README.md`
- 发现日期：2026-12-25

### OPT-009 拆分硬解阶段耗时并补齐瓶颈定位上下文

- 状态：`done`
- 优先级：P1
- 类别：可观测性 / 诊断日志
- 证据：原 `send_to_recv_ms` 把 VDEC 解码等待、D2H 拷贝、设备侧 JPEG、worker 排队混为一个总数；summary 的 `pkt_drift_ms`/`dec_drift_ms` 仅保留最后值；缺少输出尺寸/像素格式/设备号/错误/资源等上下文，无法区分硬件解码、回传、worker 与消费侧瓶颈。
- 建议：在 VisionSdkVdec 侧埋点拆分硬解阶段并聚合 D2H 字节/带宽，补 VDEC 计数器、上下文与窗口漂移统计；保持原有 `ASCEND_DEC_LOG*` 与既有字段兼容。
- 完成结果：新增 `vdec_frame_ms`/`vdec_get_wait_ms`/`d2h_ms`/`device_jpeg_ms`/`worker_iter_ms`/`queue_wait_ms`/`vdec_queue_len`/`d2h_bytes` 与 `d2h_bytes_per_s`/`d2h_gbps`；新增 `send_buf_full_retry`/`send_buf_full_wait_ms`/`send_error`/`get_error`/`get_empty`/`display_skip`、`pkt_drift_stats_ms`/`dec_drift_stats_ms`、`width`/`height`/`pix_fmt`/`out_width`/`out_height`/`device_id`/`transport`/`device_jpeg`/`jpeg_quality`、`error_count`/`error_total`/`last_error`/`last_error_age_ms`、`rss_mb`/`hwm_mb`/`threads`/`fds`、`mono_ms`/`schema_v=2`；同步 `docs/DIAGNOSTICS.md`、skill 字段参考与 analyzer 报告/测试。
- 风险与回滚：仅新增字段与计数，原有字段与环境变量不变；软解时硬解字段为 -1/0；回滚可删除新增字段与埋点。
- 涉及路径：`include/log.hpp`、`src/log.cpp`、`src/vision_sdk_vdec.cpp/.h`、`src/decoder.cpp`、`docs/DIAGNOSTICS.md`、`skills/decoder-log-analysis/`
- 发现日期：2026-12-26

### OPT-010 诊断日志写盘原子化、大小轮转与线程级 CPU

- 状态：`done`
- 优先级：P2
- 类别：可观测性 / 日志运维
- 证据：原 `trace_write_line` 用 `fwrite+fputc+fflush` 写共享文件，多进程写同一文件时 stdio 缓冲可能交错，且 append-only 无上限；`cpu_pct` 仅进程级，无法区分解码循环线程与消费线程开销；每次 summary 需打开 3 次 `/proc/self/status`。
- 建议：日志写盘改为 `O_APPEND` 单次 `write()`，新增 `ASCEND_DEC_LOG_MAX_MB` 按大小轮转（`<file>.1`，`flock` 串行化）；补充线程级 CPU 字段；summary 的 `/proc/self/status` 一次性读取。
- 完成结果：`trace_write_line` 改为 `open(O_APPEND)` + 单次 `write()`，支持 `ASCEND_DEC_LOG_MAX_MB` 轮转（含多进程 inode 变化跟随重开与 `<file>.lock`）；summary 新增 `decode_thread_cpu_pct`/`consumer_thread_cpu_pct`；`read_proc_status()` 单次读取 RSS/HWM/Threads；同步 DIAGNOSTICS/skill 字段说明。
- 风险与回滚：默认 `ASCEND_DEC_LOG_MAX_MB=0` 不轮转，行为与原实现一致；多进程轮转为尽力而为（`.1` 覆盖旧备份）；回滚可恢复原 `fopen/fwrite` 实现。
- 涉及路径：`src/log.cpp`、`docs/DIAGNOSTICS.md`、`skills/decoder-log-analysis/references/ascend-dec-log.md`
- 发现日期：2026-12-26

### OPT-112 使用 pinned host buffer + 单次连续 D2H（消除 pageable 回传瓶颈）

- 状态：`done`
- 优先级：P0
- 类别：性能（Host 回传 / 内存）
- 证据：`src/vision_sdk_vdec.cpp` 的 worker 当前在每帧取帧后用
  `av_frame_get_buffer()` 分配 pageable host `AVFrame`，并对 Y/UV 平面执行两次
  `aclrtMemcpy(..., ACL_MEMCPY_DEVICE_TO_HOST)`；1080p 每帧约 3.11MB。
  裸拷贝实测：pageable `malloc` → 1.36 GB/s，`aclrtMallocHost` pinned → 17.92 GB/s（约 13×）；
  解码路径 1080p 64 路同步 5s 约 1034 fps / 3.22 GB/s，720p 2467 fps / 1.38MB ≈ 3.41 GB/s，
  同时 VDEC 利用率仅 9%/7%、CPU 约 3.7%，说明当前瓶颈是 pageable host 回传路径而非物理 VDEC 算力。
- 问题与影响：每帧完整 NV12 D2H 是当前吞吐主瓶颈；pageable 内存还会引入驱动 staging copy，
  导致多路/双芯无法按硬件能力扩展，且低帧率场景也会为每帧付出回传成本。
- 建议：
  1. worker 取帧时改用 `aclrtMallocHost` 分配 pinned host buffer，通过 `av_buffer_create` +
     自定义释放回调 `aclrtFreeHost` 挂到 `AVFrame::buf[0]`，手动设置 `data/linesize`；
  2. 设备侧帧为连续 NV12 时，用**一次 `aclrtMemcpy`** 拷完整 `width_stride * height_stride * 3 / 2`，
     替代当前 Y/UV 两次拷贝；
  3. 增加 pinned buffer pool/ring 复用，避免每帧 `aclrtMallocHost`/`aclrtFreeHost` 开销；
  4. 可选用 `aclrtMemcpyAsync` + stream 双缓冲 overlap，同时保留环境变量/配置回退到 pageable 路径。
  保持 `include/decoder.h` 公共接口、CLI、Python API 不变。
- 验收标准与验证命令：`bash build.sh all` 通过；
  `SAMPLE_MP4=temp/test_1080p25_30s.mp4 python3 -m pytest test/test_decoder_smoke.py -q` 2 passed；
  同口径 64 路 1080p 同步 5s 聚合 fps 相对基线（约 1034 fps）≥ 2×，并记录实际 D2H 带宽与
  VDEC/CPU 利用率；前 10 帧 JPEG 与基线 MD5 一致；无通道泄漏/关闭异常；
  `aclrtMallocHost` 失败时可回退 pageable 且不崩溃。
- 完成结果：
  1. `worker_loop()` 改为 pinned host buffer + 单次连续 NV12 D2H，通过 `av_buffer_create` + 自定义回调归还缓冲池；
  2. 新增进程级 pinned buffer pool（按 device 复用，默认上限 64MB，`PY_VIDEODEC_PINNED_POOL_MB` 可调，`0`=不复用）；
     `PY_VIDEODEC_D2H_PINNED=0` 回退原 pageable `av_frame_get_buffer` 路径；
  3. `close()` 先 `clear_queue()` 再销毁 VDEC/VENC 通道与 ACL context；实测 context 销毁后
     `aclrtFreeHost` 也返回 0，但正常路径会在 context 有效时释放；
  4. 64 路 0/1 1080p 同步 5s：pinned **6587.7 fps / 20.49 GB/s**，同口径 `--no-pinned` pageable
     **995.3 fps / 3.10 GB/s**（6.6×）；相对 1034 fps 基线约 6.4×；`time -f` 实测 CPU ~690%（16 路 ~340%）；
     `npu-smi` 的 AICore 指标不反映 VDEC 利用率（见 USAGE 探针说明）；
  5. 前 10 帧 JPEG 与 `--sw` 基线 MD5 一致（`7ffa733a...`）；Python 连续创建/释放 10~20 次正常、
     RSS ~880MB 稳定（无持续增长）；
  6. 验证命令：`python3 test/bench_vision_sdk_throughput.py --input temp/test_1080p25_30s.mp4
     --devices 0,1 --parallel 64 --window 5`（加 `--no-pinned` 对比）；
     `SAMPLE_MP4=temp/test_1080p25_30s.mp4 python3 -m pytest test/test_decoder_smoke.py -q` 2 passed。
  未做项：`aclrtMemcpyAsync` + stream 双缓冲 overlap 保留为后续可选优化（当前已不再是主瓶颈）。
- 风险与回滚：pinned 内存释放涉及线程/ACL context 与帧生命周期，需确认 `aclrtFreeHost` 调用时机；
  通过回退开关保留原 pageable 实现，按需回滚。
- 涉及路径：`src/vision_sdk_vdec.cpp`、`src/vision_sdk_vdec.h`、`test/`、`docs/`
- 发现日期：2026-12-25

### OPT-113 VDEC/VPC 预缩放或裁剪，减少每帧 D2H 字节数

- 状态：`done`
- 优先级：P1
- 类别：性能（带宽 / 分辨率）
- 证据：当前 `VisionSdkVdec::send_packet()` 传给 `hi_mpi_vdec_send_stream` 的
  `hi_vdec_pic_info.width/height` 为 0（不缩放）；1080p → 720p 的 D2H 字节从 3.11MB 降到 1.38MB，
  实测 720p 吞吐 2467 fps 约为 1080p 1034 fps 的 2.4 倍；360p（0.35MB）达到约 4775 fps，
  此时有效带宽降到 1.65 GB/s，说明回传量下降后开始撞到每帧/通道/进程上限。
- 问题与影响：很多下游只需要 720p/360p、局部 ROI 或固定输入尺寸，却回传完整 1080p NV12；
  单纯增加路数无法突破回传瓶颈。
- 建议：在保持默认输出尺寸不变的前提下，增加可选的解码输出尺寸/ROI 配置
  （VDEC `resize` 或设备侧 VPC crop/resize），按 VDEC 对齐要求（宽 16 / 高 2，范围 128..4096）
  输出缩小后的帧再 D2H；CLI/Python 可选择输出尺寸，默认仍为输入原分辨率。
- 验收标准与验证命令：1080p 输入配置 720p/360p 输出时，`src_width/src_height`、
  `AVFrame` 宽高与输出帧数正确；D2H 字节数按目标帧大小下降，吞吐提升；
  默认配置下 `test_decoder_smoke.py` 输出与当前一致；非法/非对齐尺寸有明确报错。
- 完成结果：
  1. `VisionSdkVdec::open()` 新增 `out_width/out_height`，在 `send_packet` 中设置
     `hi_vdec_pic_info.width/height` 并按其对齐 stride 分配 picture buffer；校验宽 16/高 2 对齐、128..4096；
  2. `VideoDecoder::set_output_size(w,h)` 接入：满足对齐时硬解走 VDEC resize，否则保留原分辨率 +
     swscale（兼容旧调用方）；`PY_VIDEODEC_VDEC_RESIZE=0` 可禁用硬 resize；
  3. Python `output_width/output_height` 自动走硬 resize；CLI 新增 `--resize WxH`（非法/非对齐明确报错）；
     worker 区分显示宽高（`AVFrame.width/height`）与 stride（`linesize`/D2H 字节数）；
  4. 实测 16 路 0/1 3s 窗口：1080p 原生 **6330.4 fps / 19.69 GB/s**；1280x720 **7927.7 fps / 10.96 GB/s**
     （1.38MB/帧）；640x360 **8196.0 fps / 2.83 GB/s**（0.35MB/帧）；输出 `AVFrame`/JPEG 尺寸分别
     校验为 1280x720 / 640x360；
  5. 验证命令：`python3 test/bench_vision_sdk_throughput.py --input temp/test_1080p25_30s.mp4
     --devices 0,1 --parallel 16 --window 3 --resize 1280x720`；默认配置 smoke 2 passed。
- 风险与回滚：缩放会改变输出分辨率，需确保调用方明确选择；默认关闭即可回滚，
  并注意 VDEC resize 与编码 profile/参考帧链的兼容性。
- 涉及路径：`src/vision_sdk_vdec.cpp`、`src/decoder.cpp`、`include/decoder.h`、CLI/Python 绑定、`test/`
- 发现日期：2026-12-25

### OPT-114 设备侧 JPEG 编码 / 推理零拷贝路径

- 状态：`done`（接口层；业务模型接入在仓库外）
- 优先级：P1
- 类别：架构 / 性能（避免整帧 D2H）
- 证据：CLI 的 `save_frame()` 目前先由解码核心回传完整 host NV12，再用 `swscale` 转码、
  FFmpeg 内置 MJPEG 编码后写盘；Python 路径也要回传 host NV12 再转 BGR。
  1080p 每帧 3.11MB，1k fps 已消耗约 3.2GB/s 回传；设备侧能力（VPC 色彩转换/缩放、JPEGE、
  NPU 推理）尚未利用。
- 问题与影响：即使最终只需要一张 JPEG 或一个检测结果，也要搬运整帧原始 NV12；
  回传字节数比压缩结果高 1~2 个数量级，带宽利用率低。
- 建议：
  1. CLI 存图路径增加设备侧 VPC → JPEGE 选项，D2H 只回传压缩 JPEG 字节；
  2. AI/推理场景增加设备侧帧回调/句柄接口（沿用 `AV_PIX_FMT_ASCEND`/设备地址或新适配层），
     让 ACL/MindSpore/VisionSDK 直接在设备侧消费解码帧，回传检测结果；
  3. 保持现有 host `AVFrame` 路径为默认/回退，不破坏 `include/decoder.h` 现有调用方。
- 验收标准与验证命令：JPEG 路径单帧 D2H 字节数相对 NV12 明显下降（目标 ≥5×，以实测压缩比记录），
  输出图片与当前路径可比（尺寸/PSNR/抽帧人工检查）；零拷贝推理路径不产生整帧 D2H；
  `bash build.sh all`、`test/test_decoder_smoke.py` 通过，默认 host 路径行为不变。
- 完成结果（CLI 设备侧 JPEG 已落地；推理零拷贝仍待下游接入）：
  1. `VisionSdkVdec` 新增可选设备侧 JPEGE 通道：VDEC 帧直接送 `hi_mpi_venc_send_frame`，
     仅 D2H 压缩 JPEG 字节（`AVFrame::data[0]`，`format=AV_PIX_FMT_NONE`，`pkt_size`=字节数）；
     VENC `buf_size` 需按 16 对齐尺寸估算（1080 按 1088 行），`set_jpeg_param` 需先 `get_jpeg_param`；
  2. `VideoDecoder::set_device_jpeg(bool, quality)` + `output_is_jpeg()`；CLI 新增
     `--device-jpeg --jpeg-quality <1-99>`（需硬解，失败/软解自动回退 host NV12 + FFmpeg MJPEG）；
     默认关闭，`include/decoder.h` 既有调用方与 Python API 不变；
  3. 实测（16 路 0/1 3s 窗口，q=90）：**3320.4 fps / 0.42 GB/s**，平均 **126134 B/帧**（相对 3.11MB
     约 **24.7×** 回传下降）；输出 JPEG 为 1920x1080/1280x720 合法图片，抽帧目视与 host 路径一致；
     已知差异：JPEGE 输出为 limited-range YUV，相比 swscale→MJPEG 有 ~14 级色阶偏移（PSNR ~19.6~24dB），
     需要逐像素一致时用默认 host 路径；
  4. 验证命令：`bash build.sh cli`；`./build/ascend_decoder -i temp/test_1080p25_30s.mp4 -o /tmp/dj
     -f 0 -n 10 --device-jpeg`；`python3 test/bench_vision_sdk_throughput.py --input temp/test_1080p25_30s.mp4
     --devices 0,1 --parallel 16 --window 3 --device-jpeg --json`；
  5. 设备侧帧回调接口（原 OPT-114b 接口层，2026-12-26）：`include/decoder.h` 新增 `DeviceFrameView`
     / `DeviceFrameCallback` 与 `VideoDecoder::set_device_frame_callback()`（须在 open 前设置）；
     硬解 worker 直接以设备 NV12 地址回调下游，跳过整帧 D2H；`read_frame()` 返回元数据帧
     （format=AV_PIX_FMT_NONE、data[0]=nullptr、width/height/pts/pict_type 有效）；回调在 worker
     线程执行（ACL context 已设置），软解回退时回调不生效（`device_frame_callback_active()==false`）；
     新增 `test/test_device_callback.cpp/.py`：47 帧硬解样本回调 47 次、meta_frames==frames、
     日志 `d2h_bytes=0`、`device_callback=true`、`d2h_bytes_per_s=0`；业务模型（ACL/MindSpore/VisionSDK）
     接入由调用方在回调内消费设备帧完成，不在本仓库范围。
- 风险与回滚：设备侧编码/推理涉及额外通道与资源竞争（JPEGE 与 VDEC 通道/内存），
  需要做通道释放与多路回归；以可选开关接入，失败回退原 host 路径。
- 涉及路径：`src/ascend_decoder.cpp`、`include/decoder.h`、`src/decoder.cpp`、`src/vision_sdk_vdec.cpp/.h`、
  `src/py_ascend_decoder_bind.cpp`、`test/`
- 发现日期：2026-12-25

### OPT-115 低频取帧在 D2H 前跳过不需要的输出帧

- 状态：`done`
- 优先级：P2
- 类别：性能（回传 / 低频场景）
- 证据：`src/py_ascend_decoder_bind.cpp` 的后台线程全速调用 `decoder_->read_frame()`，
  `worker_max_fps_`（`target_fps`）只限制转换/发布到最新帧槽；而 `VisionSdkVdec::worker_loop()`
  在每次 `hi_mpi_vdec_get_frame` 后都立即执行完整 NV12 D2H。
  因此 `target_fps=2` 等低频取帧场景仍为 25fps 帧率付出全部 D2H；`stream.need_display`/
  VDEC `skipInterval` 目前未被利用。
- 问题与影响：低频业务（2fps、关键帧）回传浪费与全速一样，成倍挤占共享回传带宽，
  46/60 路场景上层只取低频帧但底层仍搬运全部帧。
- 建议：在解码核心中增加按 `target_fps`/时间戳的输出帧选择：
  - 送包时将不需要输出的帧标为 `stream.need_display = HI_FALSE`（或使用 VDEC skipInterval），
    worker 对 `need_display == HI_FALSE` 的帧不执行 D2H，仅释放设备帧；
  - 保留参考帧链与关键帧；解复用层稀疏仍用于从源头减少解码负载；
  - 默认行为保持全帧输出，可配置开关与 `target_fps` 联动。
- 验收标准与验证命令：`target_fps=2` 单路 25fps 样本时，D2H 帧数/字节降到约 2fps 对应量级
  （目标 ≤ 1/10 全帧回传量），`decode_frame()` 输出节奏仍约 500ms，无丢关键帧/花屏；
  全量 `decode_mode=0` 输出帧数不变，`test_decoder_smoke.py` 通过。
- 完成结果：
  1. `VisionSdkVdec::send_packet(pkt, display)` 按 `display` 设 `need_display`；`VideoDecoder::set_display_fps(fps)`
     按包 PTS/time_base 计算显示间隔，在 `read_frame()` 送包前决定 `display`；worker 对
     `need_display=HI_FALSE` 帧释放设备帧、不做 D2H；
  2. Python 构造参数 `target_fps>0` 且硬解（且非 `only_key_frame`、非 `decode_mode=2`）时自动启用；
     worker 在其生效期间关闭双重 pacing，避免两套节拍叠加把输出砍半；软解仍走 worker pacing；
     CLI 新增 `--decode-fps <fps>`；默认 `0` 全帧输出不变；
  3. 实测 30s/750 帧 1080p 样本：默认返回 750 帧；`--display-fps 2` 返回 **60 帧**
     （D2H 帧数/字节降至 1/12.5，接近 2fps×30s 预期），`--decode-fps 2` CLI 同结果；
     修复非显示帧/extradata 的 `pic_buf` 未归还泄漏（多路跳帧会耗尽设备内存）；
     64 路 0/1 全样本单循环 `display_fps=2`：解码吞吐约 **12434.7 源 fps**、仅 **3840 帧 D2H**
     （~994.8 fps 返回），0 错误；
  4. 验证命令：`./build/ascend_decoder -i temp/test_1080p25_30s.mp4 -o /tmp/f2 -f 0 --decode-fps 2`
     应保存 ~60 张；`python3 test/bench_vision_sdk_throughput.py --input temp/test_1080p25_30s.mp4
     --devices 0 --parallel 1 --window 0 --loops 1 --display-fps 2 --json` 应 `frames≈60`；
     默认 smoke 2 passed。
- 风险与回滚：跳过显示帧不能破坏 H.264/H.265 参考链，需覆盖 B 帧/GOP 场景；
  通过开关默认关闭，逐项回退。
- 涉及路径：`src/vision_sdk_vdec.cpp/.h`、`src/decoder.cpp`、`src/py_ascend_decoder_bind.cpp`、`test/`
- 发现日期：2026-12-25

### OPT-116 固化 VisionSDK 吞吐/通道基准脚本与回归数据

- 状态：`done`
- 优先级：P2
- 类别：测试与验证
- 证据：本次吞吐/通道数据来自临时 `/tmp` 基准程序与手工同步驱动；仓库现有测试
  未覆盖 `h265_visionsdk` 路径，也无固定命令复现 0/1 芯片的上限、D2H 带宽和通道探测数据。
- 问题与影响：OPT-112/113/114/115 的收益无法在仓库内自动回归，容易再次出现口径不一致
  （例如 pageable/pinned、同步窗口/启动错峰、0/1 单卡共享带宽）。
- 建议：新增仓库内基准脚本（如 `test/bench_vision_sdk_throughput.py` + 小型 C++ harness）：
  支持 `--devices 0,1`、并行路数、同步 barrier、固定窗口/全文件、分辨率/输出尺寸、
  pinned 开关、`--json`；输出总/每芯片 fps、有效 D2H GB/s、worker 错误和各通道创建统计；
  并补一个轻量通道上限探针记录每芯片成功通道数/泄漏通道提示。
- 验收标准与验证命令：仓库内一条命令可复现 1080p/720p/360p 与 0/1 单/双芯结果；
  `--json` 字段包含 `fps/total_frames/elapsed/by_device/d2h_bytes_per_s/errors`；
  无残留进程/通道，结果记录到 `docs/TEST_REPORT.md` 或本文件变更记录。
- 完成结果：
  1. 新增 `test/bench_visionsdk.cpp`（单 worker 同步门 + 固定 window/loops + `--output`/`--display-fps`/
     `--device-jpeg`/`--json`）与 `test/bench_vision_sdk_throughput.py`（按设备轮询启 worker、ready/go
     同步、自动编译 harness、JSON 汇总 `fps/total_frames/elapsed/by_device/d2h_bytes_per_s/errors`）；
  2. 新增 `test/probe_vdec_channels.cpp/.py` 轻量通道上限/泄漏探针：dev0 256/256，dev1 250/256，
     定位 dev1 残留/异常通道 7/13/14/33/37/51（`HI_ERR_VDEC_SYS_NOT_READY`）；同时修复
     `VisionSdkVdec::create_channel` 遇到该错误提前 break 的问题（现跳过继续找空闲通道）；
  3. 回归数据：1080p/720p/360p、0/1 单/双芯、pinned/pageable、跨卡 0/2 均可一条命令复现，
     具体数值见本文件「现状快照」与 OPT-112/113/114/117 完成结果；
  4. 验证命令：
     `python3 test/bench_vision_sdk_throughput.py --input temp/test_1080p25_30s.mp4 --devices 0,1 --parallel 64 --window 5`；
     `python3 test/probe_vdec_channels.py --devices 0,1 --channels 256 --json`；
     `python3 -m py_compile test/bench_vision_sdk_throughput.py test/probe_vdec_channels.py` 通过。
     注意：harness 依赖 `include/decoder.h` 与 `build/libvideodec-c++.so` 的 mtime，头文件/库变更会自动重编。
- 风险与回滚：仅新增测试/基准脚本，不影响运行时；删除脚本即可回滚。
- 涉及路径：`test/`、`docs/TEST_REPORT.md`、`docs/OPTIMIZATION.md`
- 发现日期：2026-12-25

### OPT-117 验证跨卡/跨 PCIe 链路扩展（0+2）

- 状态：`done`
- 优先级：P3
- 类别：部署 / 容量扩展
- 证据：0/1 两颗 310P3 位于同一张 Atlas 300I Duo（同 Bus-Id `0000:81:00.0`），
  64 路单芯约 1011 fps、128 路双芯约 988 fps，回传带宽均约 3.1GB/s；
  本机还有设备 2（另一张卡，Bus-Id `0000:84:00.0`）。
- 问题与影响：当前 0/1 路数扩展已被共享回传链路限制；仅在同一张卡上加流不能提升总吞吐。
- 建议：在 OPT-112/113 降低单帧回传量后，用同一基准验证 `devices 0,2`（跨卡）与 `0,1`
  （同卡）的聚合差异，确认跨卡是否能按卡线性扩展；部署按卡/PCIe 拓扑分配流。
- 验收标准与验证命令：同一同步窗口下输出 `0,1` 与 `0,2` 的总 fps、每卡 fps、D2H GB/s；
  记录拓扑/带宽约束；不改变现有设备 0/1 默认行为。
- 完成结果：
  1. 64 路 1080p 同步 5s 窗口：0/1 同卡（Bus-Id `0000:81:00.0`）**6587.7 fps / 20.49 GB/s**
     （dev0 3779.2 / dev1 2882.6 fps）；0/2 跨卡（dev2 `0000:84:00.0`）**9247.9 fps / 28.76 GB/s**
     （dev0 5330.0 / dev2 3932.8 fps），约 **1.40×**；
  2. 跨卡提升明显但未到 2×：单卡当前约 12~17 GB/s 级，跨卡仍需 32+ 路/卡才能接近上限，
     且 0/2 中 dev2 通道/资源较 dev0 少；部署按卡/PCIe 拓扑分配流（不要把全部流堆在同卡两颗芯片）；
  3. 验证命令：`python3 test/bench_vision_sdk_throughput.py --input temp/test_1080p25_30s.mp4
     --devices 0,2 --parallel 64 --window 5`（与 `--devices 0,1` 同口径对比）；
  4. 拓扑记录：`npu-smi info` 显示 0/1 位于 NPU 32768（同 Bus-Id），2 位于 NPU 32896（另一 Bus-Id）。
- 风险与回滚：仅验证与部署建议，不改默认设备选择；无运行时回滚风险。
- 涉及路径：`test/`、`docs/OPTIMIZATION.md`
- 发现日期：2026-12-25

### OPT-118 py_videodec 端到端 BGR 降拷贝 + 转换加速（P0）

- 状态：`done`
- 优先级：P0
- 类别：性能（py_videodec / BGR 转换与拷贝）
- 证据：同一 1080p H.264 样本（`target_fps=0`）实测：旧 `py_videodec.so` 单进程约 45.7~48.6fps；
  当前仓库优化前单进程仅约 38.1fps、23 进程聚合约 451.2fps。
  代码里 `worker_loop()` 每帧 `swscale → sws_buf_ → latest_bgr_.assign → decode_frame out=latest_bgr_ → numpy memcpy`
  有 3 次整帧 BGR 拷贝；且 `convert` 使用 `SWS_BILINEAR`（旧 `.so` 反汇编确认使用 `SWS_FAST_BILINEAR`）。
  分层计时确认单帧 `sws_scale` 占主导；OpenCV 4.2 `cv::cvtColor(NV12→BGR)` 单线程约 5.1ms/1080p，
  系统 swscale `SWS_FAST_BILINEAR` 约 15ms/1080p。
- 问题与影响：端到端 BGR 路径先被多余拷贝拖慢，又被 swscale 参数拖慢；吞吐与延迟都达不到
  VDEC/D2H 已提供的硬件能力。
- 建议：
  1. 新增 `VideoDecoder::convert_into()` 直写调用方连续缓冲（align=1），避免内部临时缓冲二次拷贝；
  2. `py_videodec` 使用 `pending_bgr_`/`latest_bgr_` 双缓冲 swap，`decode_frame()` 直接从槽读入 numpy，
     消除中间向量拷贝；
  3. BGR 预览转换沿用旧 `.so` 的 `SWS_FAST_BILINEAR`（`convert()` CLI JPEG 路径仍保留 `SWS_BILINEAR`
     以保持输出一致）；
  4. 可选 OpenCV 快路径：`py_videodec` 在 CMake 找到 `OpenCV core/imgproc` 时用
     `cv::cvtColor(COLOR_YUV2BGR_NV12)`；其余格式/尺寸/非连续帧回退 `convert_into()`；
     可用 `PY_VIDEODEC_OPENCV=0` 关闭、`PY_VIDEODEC_OPENCV_THREADS` 调线程（默认 1）。
- 验收标准与验证命令：`bash build.sh all` 通过；
  `SAMPLE_MP4=temp/test_1080p25.mp4 python3 -m pytest test/test_decoder_smoke.py -q` 2 passed；
  同一样本 100 帧 `py_videodec` 单进程吞吐提升；输出 shape/dtype/连续性与帧数正确。
- 完成结果：
  1. `include/decoder.h` / `src/decoder.cpp`：新增 `convert_into()`（直写紧密 BGR，自动 resize/复用）+ `ensure_sws(..., flags)`；
     `convert()` 保持 `SWS_BILINEAR`，`convert_into()` 用 `SWS_FAST_BILINEAR`；
  2. `include/py_ascend_decoder_bind.hpp` / `src/py_ascend_decoder_bind.cpp`：
     `pending_bgr_` 直写 + swap 最新槽；`decode_frame()` 直接 memcpy 到 numpy（取消 `out=latest_bgr_` 拷贝）；
     `decode_frame()` 改三段式：释放 GIL 等帧/取槽尺寸 → 持 GIL 分配 numpy 数组（不持锁）→
     释放 GIL 后在锁内校验序号/尺寸并整帧 memcpy，整帧拷贝全程不占 GIL（多路 Python 线程互不阻塞）；
  3. 可选 OpenCV：`CMakeLists.txt` 对 `py_videodec` 增加 `ASCEND_USE_OPENCV`（默认 ON）+ `find_package(OpenCV QUIET COMPONENTS core imgproc)`，
     找到时定义 `PY_VIDEODEC_HAVE_OPENCV=1` 并链接；未找到/`-DASCEND_USE_OPENCV=OFF` 自动回退 swscale；
  4. 实测（同一 1080p 100 帧样本、target_fps=0）：
     - 优化前当前仓库单进程：约 38.1fps（约 26.2ms/帧）；
     - 加 FAST_BILINEAR/去拷贝（`PY_VIDEODEC_OPENCV=0`）：约 41.8~45.6fps；
     - OpenCV 单线程（默认 `PY_VIDEODEC_OPENCV_THREADS=1`）：**131~153fps**（约 6.5~7.6ms/帧）；
     - OpenCV 多线程（`PY_VIDEODEC_OPENCV_THREADS=64`）：单进程约 422.6fps（会占用更多 CPU）；
     - 与 sws `SWS_FAST_BILINEAR` 输出对比 PSNR≈37.4dB、平均差约 2.9 级（色度插值/舍入差异）；
       需要与旧 `.so` 对齐时置 `PY_VIDEODEC_OPENCV=0`；
  5. 验证命令：`ASCEND_TOOLKIT_HOME=/home/supervisor/Ascend/ascend-toolkit/latest bash build.sh all`；
     `SAMPLE_MP4=temp/test_1080p25.mp4 python3 -m pytest test/test_decoder_smoke.py -q` 2 passed（35.8s）；
     `PYTHONPATH=build LD_LIBRARY_PATH=build:... python3 temp/cur_one.py 100 0`（临时基准，已清理）。
- 风险与回滚：OpenCV 为可选编译依赖（找不到回退 swscale）；运行时可用 `PY_VIDEODEC_OPENCV=0` 回退；
  OpenCV 默认将进程线程池设为 1（可用 `PY_VIDEODEC_OPENCV_THREADS` 调整）；如需严格逐像素一致，
  使用 sws 回退路径；`convert()` / CLI JPEG 路径未改 flags，保持既有输出。
- 涉及路径：`CMakeLists.txt`、`include/decoder.h`、`src/decoder.cpp`、`include/py_ascend_decoder_bind.hpp`、
  `src/py_ascend_decoder_bind.cpp`、`docs/USAGE.md`、`docs/OPTIMIZATION.md`
- 发现日期：2026-12-28

## 已完成 / 已否决

| 编号 | 结果 | 证据或原因 | 日期 |
|---|---|---|---|
| OPT-001 解码核心样本冒烟测试 | done | 新增 `test/test_decoder_smoke.py`，50 帧样本全解 2 passed，未设 `SAMPLE_MP4` 时 2 skipped | 2026-12-23 |
| OPT-002 探针文档与默认路径对齐 | done | 移除 `all` 描述；默认清单 `temp/rtsp_url` 缺失报错；生产 `decode_mode=0` 口径已写明 | 2026-12-23 |
| OPT-003 探针导入路径统一 | done | `probe_ascend_capacity.py` 加入 `build/` 与仓库根；`env -u PYTHONPATH` 导入通过 | 2026-12-23 |
| OPT-004 运行环境脚本 | done | 新增 `scripts/env.sh`；`ldd` 无 `not found`；文档仅保留一处完整手工命令 | 2026-12-23 |
| OPT-005 同 channel 释放超时 | done | 同 device 默认 channel / 固定 channel_id=5 各 20 次顺序创建释放、2 路并发同 channel_id=5 均无 `Decode sem_timewait`，释放 < 2s；新增 `test/test_channel_release.py` | 2026-12-26 |
| OPT-006 两个容量探针定位 | done | `docs/USAGE.md` 与两脚本 docstring 补充适用场景说明 | 2026-12-23 |
| OPT-007 结构说明从 README 迁至 `docs/ARCHITECTURE.md` | done | README 精简为概览/快速开始/文档导航；项目结构见 `docs/ARCHITECTURE.md`，相关引用已同步 | 2026-12-22 |
| OPT-008 移除旧 FFmpeg-Ascend 定制前缀依赖 | done | 系统 FFmpeg 4.2.7 构建通过；`ldd` 无 `not found`；旧 `temp/ffmpeg`/`temp/upstream` 已删 | 2026-12-25 |
| OPT-009 硬解阶段拆分与瓶颈定位字段 | done | 硬解路径输出 `vdec_frame_ms`/`d2h_ms`/`queue_wait_ms`/`d2h_bytes` 等新字段；软解为 -1；analyzer 报告与自测通过 | 2026-12-26 |
| OPT-010 日志原子写/轮转与线程级 CPU | done | 单次 `write(O_APPEND)`、`ASCEND_DEC_LOG_MAX_MB` 轮转、`decode_thread_cpu_pct`/`consumer_thread_cpu_pct`；多进程并发日志校验通过 | 2026-12-26 |
| OPT-101 出帧完整性（EOF flush / EAGAIN 不丢包 / 本地文件不设 NOBUFFER / 关键帧标记） | done | 50 帧样本 50/50；250 帧快速全解 250/250；见 `docs/TROUBLESHOOTING.md` 3.1 | 2026-12-15 |
| OPT-102 解复用层稀疏解码（`decode_mode=2`） | done | 250 帧样本 tail0=5、tail5=30；单路负载约 1/8 | 2026-12-15 |
| OPT-103 稀疏模式关闭 worker 限速 | done | 稀疏出帧 ~1 → 2.7–3.2fps（≥ target） | 2026-12-15 |
| OPT-104 后台最新帧槽 + worker 限速（低频取帧不滞后） | done | 延迟有界（≤1/worker_max_fps_），socket 不积压 | 2026-12-15 |
| OPT-105 GIL 释放 / 断流重连 / 内存加固 | done | 60 路软解 150s：0 错误、RSS 350~385MB；见 `docs/TROUBLESHOOTING.md` 5.1 | 2026-12-15 |
| OPT-106 诊断日志 `ASCEND_DEC_LOG` + 分析 skill | done | 本地 mp4 `summary` 输出 JSONL；skill 测试 2 passed | 2026-12-22 |
| OPT-107 容量/延迟探针与批量开流工具 | done | `probe_ascend_capacity.py`、`decoder_utils.py`、`--url` 文件模式可用 | 2026-12-22 |
| OPT-108 worker deadline pacing | done | 真实 RTSP 1080p25、`target_fps=2` 稳态均值 522.5 → 500.7ms（>600ms=0） | 2026-12-22 |
| OPT-109 `optimization-roadmap.md` 合并入本文件并删除 | done | 历史对比、已完成项与有证据的后续项已收敛到本文件与 `docs/TROUBLESHOOTING.md`；无证据的未来设想不保留（避免空泛建议）；同时避免维护两份优化文档 | 2026-12-22 |
| OPT-110 包级丢 B 帧降载方案 | rejected | VisionSDK VDEC 固定 IPB、对 `skip_frame` 的行为与软解不同，且解复用层稀疏已覆盖降载需求（见 `docs/TROUBLESHOOTING.md` 3.2） | 2026-12-15 |
| OPT-111 测试报告与证据合并为 `docs/TEST_REPORT.md` | done | 原 `test-report-fps2-capacity.md` 与 `test-evidence/capacity-fps2-results.txt` 内容已并入；原文件删除 | 2026-12-22 |
| OPT-112 pinned host buffer + 单次连续 D2H + 池化 | done | 64 路 0/1 1080p：pinned 6587.7 fps / 20.49 GB/s vs pageable 995.3 fps / 3.10 GB/s（6.6×）；MD5 与基线一致；`PY_VIDEODEC_D2H_PINNED=0` 可回退 | 2026-12-25 |
| OPT-113 VDEC 硬件 resize | done | 16 路 0/1：1080p 6330.4 fps / 19.69 GB/s；720p 7927.7 fps / 10.96 GB/s；360p 8196.0 fps / 2.83 GB/s；输出尺寸正确，`--resize` 非对齐报错 | 2026-12-25 |
| OPT-114 设备侧 JPEGE / 推理零拷贝 | done | CLI `--device-jpeg` 已落地（16 路 0/1 3320.4 fps / 0.42 GB/s，约 24.7× 回传下降）；设备侧帧回调 `set_device_frame_callback` 接口与回归落地（`d2h_bytes=0`、元数据帧、47/47 回调）；业务模型接入由调用方在回调内完成 | 2026-12-26 |
| OPT-115 D2H 前按 target_fps 选帧 | done | 30s/750 帧样本 `display_fps=2` 返回 60 帧（1/12.5 回传）；CLI `--decode-fps` 与 Python `target_fps` 接入；默认 0 全帧不变 | 2026-12-25 |
| OPT-116 VisionSDK 吞吐/通道基准脚本 | done | 新增 `test/bench_vision_sdk_throughput.py` + `test/bench_visionsdk.cpp`、`test/probe_vdec_channels.py/.cpp`；JSON 字段齐全；修复 dev1 SYS_NOT_READY 通道跳过 | 2026-12-25 |
| OPT-117 跨卡 0/2 扩展验证 | done | 64 路 1080p：0/1 同卡 6587.7 fps / 20.49 GB/s；0/2 跨卡 9247.9 fps / 28.76 GB/s（约 1.40×），拓扑已记录 | 2026-12-25 |
| OPT-118 py_videodec BGR 降拷贝 + 转换加速 | done | 单进程 1080p 38.1 → 131~153fps（OpenCV 单线程）；sws 回退 41.8~45.6fps；smoke 2 passed；OpenCV 可选/可关 | 2026-12-28 |

## 待确认问题

- 业务侧推理接入（仓库外，原 OPT-114b）：设备侧帧回调接口与回归已就绪（见 OPT-114），
  需业务按目标模型/框架在回调内消费 `DeviceFrameView`；本仓库不再有未完成接口项。
- JPEGE 色阶（已确认，2026-12-26）：核对 CANN 8.3.RC1 头文件，`hi_venc_jpeg_param` 仅
  `qfactor`/量化表/`ecs_output_en`，`hi_csc_conf` 仅 `alpha`/`attr[4] reserved`，均无 YUV range
  开关；JPEGE 输出 limited-range 属于当前接口限制（与 swscale full-range 约 14 级色阶差，
  PSNR ~19.6~24dB）。逐像素一致或 full-range 继续使用默认 host NV12 + FFmpeg MJPEG 路径。
- dev1 残留通道（已知限制，2026-12-26 复测）：`test/probe_vdec_channels.py --devices 0,1 --channels 256`
  仍为 dev0 256/256、dev1 250/256，`SYS_NOT_READY` 残留通道仍为 7/13/14/33/37/51；
  用户态通道 API 无法清理，自动找空闲通道已跳过，不影响实际容量，仅在需要 256 全通道时需驱动维护窗口。

## 变更记录

| 日期 | 变更 | 验证 |
|---|---|---|
| 2026-12-22 | 初始分析；合并原 `optimization-roadmap.md` 内容并删除该文件 | `bash build.sh cli/py`、skill pytest 2 passed、`py_compile`、`git diff --check` 均通过 |
| 2026-12-22 | 测试报告与证据合并为 `docs/TEST_REPORT.md`，删除旧报告与 `test-evidence/` | `docs/` 文档合并完成 |
| 2026-12-22 | README 精简；详细内容拆到 `docs/USAGE.md`、`docs/ARCHITECTURE.md`、`docs/DIAGNOSTICS.md` | `git diff --check`、文档链接检查、skill pytest、py_compile、`bash build.sh cli/py` 通过 |
| 2026-12-23 | 完成 OPT-001/002/003/004/006；新增冒烟测试与 `scripts/env.sh`，同步探针文档与定位 | `bash build.sh cli/py`、`test_decoder_smoke` 2 passed（未设样本 2 skipped）、skill pytest 2 passed、`source scripts/env.sh` 后 `ldd` 无 `not found`、`py_compile`、`git diff --check` 均通过 |
| 2026-12-25 | 补充 VisionSDK 分支现状、0/1 双芯吞吐/D2H/通道实测，并登记后续 OPT-112~117（pinned D2H、VDEC/VPC resize、设备侧 JPEG/推理、D2H 前跳帧、吞吐基准、跨卡扩展） | 基于 2026-12-25 实测；`git diff --check` 通过 |
| 2026-12-25 | 完成 OPT-112/113/115/116/117 与 OPT-114 CLI 设备侧 JPEG；新增 pinned 池/回退、VDEC resize、`--decode-fps`、`--device-jpeg`、吞吐/通道基准脚本；修复 dev1 SYS_NOT_READY 通道自动跳过 | `bash build.sh all` 通过；`test_decoder_smoke` 2 passed；skill pytest 2 passed；`py_compile`、`git diff --check` 通过；bench 基线/对比/跨卡数据见现状快照 |
| 2026-12-25 | 修复 `need_display=HI_FALSE` 跳帧与 extradata 未归还 `pic_buf` 导致的设备内存泄漏；非显示帧不再分配输出图缓冲 | `--hw` 前 3 帧 MD5 与基线一致；`--decode-fps 2` 返回 60 帧；64 路 0/1 `display_fps=2` 单循环 3840 D2H 帧、0 错误 |
| 2026-12-25 | 完成 OPT-008：移除旧 FFmpeg-Ascend 工程遗留（`FFMPEG_ASCEND`/`ASCEND_FFMPEG_PREFIX`/`temp/ffmpeg` 前缀查找与文档、测试、旧平台措辞引用），统一使用系统 pkg-config FFmpeg | `bash build.sh all` 通过（系统 FFmpeg 4.2.7）；`source scripts/env.sh` 后 `ldd` 无 `not found`；`bash -n`、`py_compile`、`git diff --check`；CLI 软件解码冒烟成功 |
| 2026-12-26 | 完成 OPT-009：诊断日志新增硬解阶段拆分（`vdec_frame_ms`/`vdec_get_wait_ms`/`d2h_ms`/`device_jpeg_ms`/`worker_iter_ms`/`queue_wait_ms`/`d2h_bytes`）、D2H 带宽与 VDEC 计数、上下文/漂移统计/错误/资源/`mono_ms`/`schema_v`；同步 DIAGNOSTICS/skill/analyzer | `bash build.sh all` 通过；`py_compile`、skill pytest、`git diff --check`；硬解与软解 CLI 日志校验新字段 |
| 2026-12-26 | 完成 OPT-010：日志改为 `O_APPEND` 单次 `write()`，新增 `ASCEND_DEC_LOG_MAX_MB` 轮转（`<file>.1`，`flock`）与线程级 CPU 字段，summary 一次性读取 `/proc/self/status` | `bash build.sh all` 通过；skill pytest、`py_compile`、`git diff --check`；轮转与多进程并发日志校验通过 |
| 2026-12-26 | 文档同步：`ARCHITECTURE.md` 项目结构补齐 `start_nofar_with_decoder_log.sh`、吞吐基准与 VDEC 通道探针文件；skill 同步新诊断字段与硬解归因；状态快照/基线补充日志校验 | `git diff --check`、skill pytest、`py_compile` |
| 2026-12-26 | 完成 OPT-005：实机验证同 channel 创建/释放 20 次与并发同 channel 无 `Decode sem_timewait`；新增 `test/test_channel_release.py` 回归用例并同步 TROUBLESHOOTING 5.3 | 默认/固定/并发同 channel 均 0 次 `sem_timewait`，单次释放 < 2s；`bash build.sh cli/py`、`test_channel_release` 2 passed、`git diff --check` |
| 2026-12-26 | 收口待确认问题：核对 CANN 头文件确认 JPEGE/CSC 无 range 参数（保留 host 路径为逐像素一致方案）；复测 dev1 通道 250/256 与残留 7/13/14/33/37/51；OPT-114b 保留为待下游接口项 | 头文件核对：`hi_venc_jpeg_param`/`hi_csc_conf`；`probe_vdec_channels.py --devices 0,1 --channels 256 --json` 复测 |
| 2026-12-26 | 完成 OPT-114b 接口层：新增 `DeviceFrameView`/`DeviceFrameCallback` 与 `VideoDecoder::set_device_frame_callback`（硬解回调设备 NV12、跳过整帧 D2H、`read_frame` 返回元数据帧）；日志 summary 新增 `device_callback` 字段；新增 `test/test_device_callback.cpp/.py`；同步 USAGE/ARCHITECTURE/DIAGNOSTICS/skill | `bash build.sh all` 通过；`test_device_callback.py` 1 passed（47 帧回调、meta==frames、日志 `d2h_bytes=0`/`device_callback=true`/`d2h_bytes_per_s=0`）；`test_decoder_smoke.py` 2 passed；skill pytest、py_compile、`git diff --check` 通过 |
| 2026-12-26 | 修复硬解 EOF 尾帧丢失（单独提交 `fa081eb`）：`VisionSdkVdec::worker_loop` 在 flushing+BUF_EMPTY 时等待连续 200ms 无新帧再结束排空；同步 TROUBLESHOOTING 3.1 | 250 帧 `--hw` 全解 5/5 为 250/250；3s/75 帧 smoke 连续 3 次 2 passed；`bash build.sh cli/py` |
| 2026-12-28 | 完成 OPT-118（P0）：`convert_into()` 直写 BGR + latest/pending swap 消除倒拷贝；`decode_frame()` 整帧拷贝移出 GIL；BGR 预览切 `SWS_FAST_BILINEAR`；`py_videodec` 增加可选 OpenCV `cvtColor` 快路径与 `PY_VIDEODEC_OPENCV*` 开关 | `bash build.sh all` 通过；smoke 2 passed；同 1080p 样本单进程 38.1 → 131~153fps（OpenCV 单线程），sws 回退 ~42fps |

## 附：开发与提交约定

- 采用 Conventional Commits（中文描述），一次提交一个意图，精确 `git add`；
  类型：`feat` / `fix` / `perf` / `refactor` / `docs` / `chore` / `build` / `test`。
- 不提交构建产物与本地日志（`build/`、`temp/`、`logs/` 已在 `.gitignore`）。
- 提交前自检：`bash build.sh cli`、`bash build.sh py` 与相关测试通过；
  文档改动跑 `git diff --check`。
- 版本与 tag：默认只递增最小版本号（PATCH），升 MINOR / MAJOR 需用户明确同意；
  版本号改动单独一笔提交（`chore(release): 版本号升至 X.Y.Z`），在其上打附注 tag `vX.Y.Z`
  并推送，发版后在 `docs/CHANGELOG.md` 补记版本与提交 hash。
