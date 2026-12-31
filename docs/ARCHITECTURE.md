# 架构与实现说明

本文档描述工作原理、项目结构与解码实现细节；使用与构建见 [USAGE.md](USAGE.md)，
故障排查见 [TROUBLESHOOTING.md](TROUBLESHOOTING.md)，诊断日志见 [DIAGNOSTICS.md](DIAGNOSTICS.md)。

## 工作原理

- 低延迟拉流：RTSP 解复用开启 `AVFMT_FLAG_NOBUFFER`，解码器开启 `AV_CODEC_FLAG_LOW_DELAY`。

1. 打开输入并探测流信息，找到视频流
2. 按编码类型选择解码器：优先 VisionSDK DVPP VDEC 硬解（`h264_visionsdk` / `h265_visionsdk`），否则回退软解（`--hw` 可强制）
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
│   ├── vision_sdk_vdec.cpp        # VisionSDK DVPP VDEC 硬解通道（建通道/送包/取帧）
│   ├── vision_sdk_vdec.h          # VisionSDK DVPP VDEC 通道声明
│   ├── log.cpp                    # 诊断日志实现（JSONL 汇总/逐帧/CPU 采样）
│   ├── ascend_decoder.cpp         # CLI 主程序（参数解析 + JPEG 存图）
│   └── py_ascend_decoder_bind.cpp # pybind11 模块实现 + 模块注册
├── CMakeLists.txt                # CMake 构建配置（含 libvideodec-c++.so 共享库）
├── build.sh                      # 一键构建脚本（cli / lib / py / all）
├── docs/
│   ├── USAGE.md                  # 使用与构建指南（CLI / API / 部署 / 测试脚本）
│   ├── ARCHITECTURE.md           # 架构与实现说明（本文件）
│   ├── DIAGNOSTICS.md            # 诊断日志字段、判读与离线分析
│   ├── TROUBLESHOOTING.md        # 故障排查（症状 / 原因 / 处理 / 验证）
│   ├── TEST_REPORT.md            # 测试报告（容量 / 实时性 / 限速验证）
│   ├── OPTIMIZATION.md           # 优化建议、已完成项与后续规划
│   └── CHANGELOG.md              # 版本记录、tag 对应提交与版本号递增口径
├── scripts/
│   ├── env.sh                    # 运行环境初始化（检测 toolkit 并导出 LD_LIBRARY_PATH/PYTHONPATH）
│   └── start_nofar_with_decoder_log.sh  # 现场启动（开启 ASCEND_DEC_LOG* 诊断）
├── skills/
│   ├── decoder-log-analysis/     # 诊断日志分析 skill（流程 + 字段口径 + 报告脚本 + 自测）
│   └── nvr-verify-stage-a/       # 源端/NVR 阶段 A 基线取证 skill（流程 + 抓包/采样脚本 + 事件模板）
├── test/                         # 测试 / 压测脚本
│   ├── stress_decode.py          #   多路压测 + 断流注入 + RSS 观测
│   ├── repro_py_videodec_ascend.py  #   现场复现 / 出帧验证（直连或现申请 RTSP）
│   ├── probe_hw_concurrency.py   #   硬解通道容量探针（并发 / 阶梯保持 / channel_id 验证）
│   ├── probe_ascend_capacity.py  #   容量/延迟/内存探针（info/latency/capacity/latency-frames）
│   ├── bench_vision_sdk_throughput.py  # VisionSDK VDEC 吞吐基准（多设备/同步窗口/D2H）
│   ├── bench_visionsdk.cpp       #   吞吐基准 C++ harness（由上一脚本按需编译）
│   ├── probe_vdec_channels.py    #   轻量 VDEC 通道上限/泄漏探针
│   ├── probe_vdec_channels.cpp   #   通道探针 C++ harness（按需编译）
│   ├── decoder_utils.py          #   批量开流 open_many（channel_id 按 device 自动分配）
│   ├── capacity_modes.py         #   fps 定值下三档 decode_mode 容量测试（每 device 分布）
│   ├── test_channel_release.py   #   同 channel 创建/释放回归（OPT-005，SAMPLE_MP4 可选）
│   ├── test_device_callback.py   #   设备侧帧回调/零 D2H 回归（OPT-114b，SAMPLE_MP4 可选）
│   ├── test_device_callback.cpp  #   设备回调 harness（由上一脚本按需编译）
│   └── test_decoder_smoke.py     #   解码核心样本冒烟测试（pytest，SAMPLE_MP4 可选）
├── build/                        # 构建目录（不纳入版本管理）
│   ├── cpp/                      #   cli / lib 的 CMake 构建树
│   ├── py/                       #   py 模块的 CMake 构建树
│   ├── ascend_decoder            #   CLI 可执行文件
│   ├── libvideodec-c++.so        #   共享解码核心（C++ 链接）
│   └── py_videodec.so            #   pybind11 模块（import py_videodec）
└── README.md
```

## RTSP 打开与海康 openUrl

打开 RTSP 时**不设置 `allowed_media_types`**（FFmpeg 默认建全部轨）。
历史版本的 `py_videodec` 曾限制为 `allowed_media_types=video`，只 SETUP 视频轨，导致海康
openUrl 网关在 PLAY 阶段返回 500（网关要求 SDP 里所有轨都 SETUP 完才放行）。
本实现建双轨，PLAY 即放行；详见 [TROUBLESHOOTING.md](TROUBLESHOOTING.md) 2.1。

## 多路硬解与 channel_id

VisionSDK VDEC 创建通道时会从指定 `channel_id` 起查找空闲通道（`channel_id<0` 时从 0 起）；
显式传入被占用时会打印提示并自动使用空闲通道。同一 device 并发多路硬解时，建议给每路分配
**互不相同**的 `channel_id`（0..N-1；不同 device 各自从 0 起；同一摄像头断流重连/重建时沿用同一编号），
以便稳定复现与排查；也可交由自动分配。

实测（310P3 双 device、1080p H.264/H.265，全程保持解码）：**48 路同时常驻硬解、
每路 ~21-27fps 实时、0 回退、未到上限**（阶梯保持测试见
`test/probe_hw_concurrency.py --ladder`）。被强杀进程可能泄漏低位 channel，
测试可用 `--channel-base 100` 规避，详见 [TROUBLESHOOTING.md](TROUBLESHOOTING.md) 2.3。

## 后台解码线程、最新帧与断流重连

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
  避免 60 路重连时刷屏。

## 解码帧型与稀疏解码（decode_mode / sparse）

VisionSDK VDEC 固定使用 IPB 模式，**不实现 `skip_frame`**，因此单靠 `skip_frame`（`decode_mode=1/2`
原来只设它）对硬解**无效**，VDEC 仍全量解码。为此在**解复用层**新增稀疏解码：

- `decode_mode=2`（或 `--keyframe-only` / py `decode_mode=2`）只放行**关键帧及其后
  `sparse_tail` 个 P 帧**，其余包直接丢弃，真正降低 VDEC 负载（每段仍从关键帧起解，
  参考链完整，不花屏）。`sparse_tail` 显式值即保留帧数；`<0` 时按
  `N=ceil(target_fps×GOP)+1` 自动估算（首个 GOP 先只解关键帧）。
- `decode_mode=1`（仅 I/P，丢 B）仍只设 `skip_frame`，对**软解**生效；VisionSDK VDEC 固定
  IPB，无法在解复用层区分 P/B，故对硬解无效果（保留兼容）。

实测（10s/250 帧、GOP=50 的样本）：全解 250 帧；`sparse_tail=0` 解 5 帧；
`sparse_tail=5` 解 30 帧。

> 权衡：稀疏解码以“少解”换负载，但最新帧的新鲜度受 GOP 影响（tail 越小、丢弃段越长，
> 帧越旧）。低延迟优先的场景请用全解或较大的 `sparse_tail`；纯低频取帧（如 1fps）
> 可用稀疏以大幅降 VDEC 占用。

## 出帧完整性修复

- **EOF flush**：昇腾 VDEC 异步出帧，旧实现在 `av_read_frame` 见 EOF 时直接关流，
  管线里未产出的尾帧全部丢失（曾出现 VDEC“出 49 帧”而应用“解码 0 帧”）。现在 EOF 时
  送 `flush(NULL)` 并逐帧排空到 `AVERROR_EOF`（含 `EAGAIN` 重试）。
- **送包不丢包**：`avcodec_send_packet` 在“已有一帧待取”时会返回 `EAGAIN`，旧实现
  直接丢包（快速读文件时每几十帧丢 1 帧）。现在保留该包，先 `receive` 腾空再重试。
- **本地文件不再设 `AVFMT_FLAG_NOBUFFER`**：该标志会让 mp4 带 B 帧码流按 PTS 而非 DTS
  顺序出包，硬解参考帧错乱大量丢帧（实测 50 帧只出 20 帧）。仅 RTSP 保留（低延迟）。
- **关键帧标记**：VisionSDK VDEC 路径不设置 `AVFrame.key_frame`，改用解码核心维护的
  “关键包后的第一帧”（`last_packet_key()`），`only_key_frame=1` 才真正可用。
