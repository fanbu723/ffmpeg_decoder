# 昇腾解码优化路线图（Ascend Decoder Optimization Roadmap）

本文件集中记录 `ascend_decoder` / `py_ascend_decoder` 的性能与健壮性优化：
**已完成**、**后续规划**、**已知问题**、**提交规范** 与 **验证命令**。
新增/调整优化项时请同步更新本文件，保持“计划—实现—验证”可追溯。

- 维护约定：每项优化标注 `状态`（已完成 / 计划中 / 评估中 / 暂缓）与 `验证方式`。
- 关联资料：`README.md`（使用与原理）、`ffmpeg/ffmpeg_build.ascend.sh`（官方 FFmpeg 编译）。
- 硬件/环境：Atlas 300I Pro（310P3）、CANN `ascend-toolkit/latest`、FFmpeg-Ascend（官方补丁 + FFmpeg n4.4.1）。

---

## 1. 已完成优化

> 基线：`origin/ascend-ffmpeg`（`6e020cc`）→ 当前；代码改动约 **+577 / −21 行**（不含文档/测试）。
> 说明：昇腾插件 `ascend_dec.c` 实现了自定义的 `receive_frame`（自拉包的阻塞循环），
> 且**未实现 `skip_frame`/`AVDISCARD`**。多项优化都围绕这一特性设计。

### 1.1 前后对比总表

| # | 优化 | 之前（问题 / 表现） | 现在（方案 / 效果） | 实测前后对比 | 提交 |
|---|------|--------------------|--------------------|--------------|------|
| D1 | **EOF flush 排空尾帧** | 异步 VDEC 尾帧滞留；`av_read_frame` EOF 直接 `close_stream` 不 flush（插件“出 49 帧”、应用“解码 0 帧”） | EOF 置 `draining` + `av_usleep(100ms)` + `send_packet(nullptr)`，逐帧排空到 `AVERROR_EOF`；`EAGAIN` 用 `flush_pending_` 重试 | 50 帧样本 **0 → 50/50** | `c2cfd30` |
| D2 | **送包 `EAGAIN` 不丢包** | 快速读文件时 `send_packet` 因“已有一帧待取”返回 `EAGAIN`，旧实现直接丢包（每几十帧丢 1） | 保留未送出的包（`pkt_pending_`），先 `receive` 腾空输入再重试同一包 | 250 帧 **248 → 250/250** | `c2cfd30` |
| D3 | **本地文件不设 `AVFMT_FLAG_NOBUFFER`** | 该标志使 mp4/mov 跳过按 DTS 排序的包缓冲，带 B 帧码流按 PTS 出包、参考错乱（50 帧只出 20） | `NOBUFFER` 仅对 RTSP 设置；本地文件保持正常包序（低延迟仅对流有意义） | 50 帧 **20 → 50** | `c2cfd30` |
| D4 | **关键帧标记改用核心状态** | 插件不设置 `AVFrame.key_frame/pict_type`，py `only_key_frame=1` 恒取不到帧 | 核心维护“关键包后的第一帧”（`pending_key_frame_`/`last_packet_key()`），py 改用该标志 | 关键帧 **恒空 → 正常输出** | `c2cfd30` |
| D5 | **解复用层稀疏解码** | 插件忽略 `skip_frame`，`decode_mode=1/2` 对硬解无效，VDEC 全量解码（25fps/路） | `decode_mode=2`/`--keyframe-only` 只放行“关键帧 + 其后 `sparse_tail` 个 P 帧”；`sparse_tail<0` 按 `N=ceil(target_fps×GOP)+1` 自动估算 | 250 帧：全解 250 **→ tail0=5 / tail5=30**；单路负载约 **1/8** | `c2cfd30` |
| D6 | **CLI / py 接口** | CLI 无 `--sw/--decode-mode/--sparse-tail/--keyframe-only`；py 无稀疏入口 | CLI 增上述参数；py `RtspDecoder` 增尾部 `sparse_tail`（默认 -1，向后兼容），`decode_mode=2` 自动接稀疏 | `--sw` **50/50**；`--keyframe-only` **5 帧** | `c2cfd30` |
| D7 | **稀疏模式关闭 worker 限速** | 稀疏帧按 GOP 突发到达，叠加 worker 固定限速，GOP≈1s 时约 **1fps**（低于 target） | 稀疏模式 `worker_max_fps_=0`（稀疏本身已由关键帧+tail 限帧数） | 约 **1 → 2.7–3.2fps**（≥target） | `8408e2f` |
| D8 | **worker 限速改固定到期节拍（deadline pacing）** | `last_convert_at=now` 从上次转换开始累计，转换耗时/取帧量化逐帧叠加；target_fps=2 实测均 ~522–528ms（目标 500ms） | `next_due` 按固定 1/fps 步进；首个发布帧对齐到期时刻；落后 >1 周期重置并置 `pacing_late_reset`，避免连发补帧 | 真实 RTSP 1080p25：稳态均值 **522.5 → 500.7ms**（38 间隔，>600ms=0） | `fceed6f` |
| B1 | **官方 FFmpeg 编译脚本** | 无可重复的官方昇腾 FFmpeg 构建；不使用个人 fork | `ffmpeg/ffmpeg_build.ascend.sh` 固定官方 `Ascend/VisionSDK` 补丁 commit + SHA256，生成 `acl_dump.h` include overlay，幂等构建 + 冒烟 | `hwaccels=ascend`、`h264/h265/mjpeg_ascend` 齐全，硬解冒烟 **rc=0** | `85a6d4d` |
| T1 | **容量测试工具** | 无面向“fps 定值 / 三档 / 每芯片”的容量工具 | `test/capacity_modes.py`：阶梯保持、每 device hw/sw 分布、`--channel-base` 规避泄漏通道 | 三档/每芯片容量可复跑（见 §6） | `6d4cdae`,`0d86cf9` |
| T2 | **文档 / 测试报告** | 无优化规划与测试报告 | `docs/optimization-roadmap.md`、`docs/test-report-fps2-capacity.md`、脱敏证据 | 测试报告结论 **PASS（10/0/2）** | `5cb7a99`..`e42df6a` |

### 1.2 关键代码位置

- `src/decoder.cpp::read_frame()` — D1/D2/D4/D5 的读包/送包/排空/稀疏状态机。
- `src/decoder.cpp::open_stream()` — D3 的 `NOBUFFER` 条件设置。
- `src/decoder.cpp::set_keyframe_only()/set_target_fps()` — D5 稀疏配置。
- `src/py_ascend_decoder_bind.cpp` — D4/D6/D7/D8 py 侧接线；`worker_loop()` 的 `next_due` 限速节拍。
- `src/ascend_decoder.cpp` — D6 CLI 参数。
- `ffmpeg/ffmpeg_build.ascend.sh` — B1 官方 FFmpeg 编译。
- `test/capacity_modes.py` — T1 容量测试。
- `docs/optimization-roadmap.md`、`docs/test-report-fps2-capacity.md` — T2 文档/报告。

---

## 2. 后续规划

按“价值 / 风险”排序。每项标注建议实现要点与验收标准，落地时请更新状态与实测数据。

### P1. VDEC 侧 resize（计划中，低风险）
- 目标：利用插件 `resize` AVOption（`h264_ascend/h265_ascend` 支持），让 VDEC 直接输出到目标分辨率，减少 D2H 拷贝与 swscale 缩放开销。
- 方案：`VideoDecoder` 增 `set_output_size(w,h)`；`open_decoder()` 在硬解且 `w%16==0 && h%2==0 && 128<=w,h<=4096` 时向 `avcodec_open2` 传 `resize=WxH`；不满足对齐则回退现有 sws 缩放。py `output_width/height` 直接走该路径。
- 权衡：只降输出带宽/拷贝，**不减少解码复杂度**；对齐约束需严格校验，否则插件 open 失败。
- 验证：720p 样本 resize 到 640x360 后 `src_width()`/输出尺寸正确、图像无花屏；对比转换耗时与 D2H 拷贝下降。
- 涉及：`decoder.h/.cpp`、`py_ascend_decoder_bind.*`。

### P2. 硬件 CSC / 减少主机拷贝（评估中，中高风险）
- 目标：替代 `NV12 → 主机 → swscale → BGR`，降低 CPU 与总线带宽。
- 方案候选：
  1. 插件 `AV_PIX_FMT_ASCEND` 硬件帧 + `av_hwframe_transfer_data`/DVPP/AIPP 做 CSC；
  2. `convert_into()` 复用调用方缓冲、消除 py 侧 `latest_bgr_` 整帧拷贝（对齐 sophon 的 buffer pool 做法）。
- 权衡：需自建 ascend hwdevice/hwframes 上下文；最终给 numpy 仍需 D2H，收益取决于是否能在设备侧完成 CSC。
- 验证：抓帧正确性（与 sws 结果比对 PSNR/肉眼），对比单帧转换耗时与 CPU 占用。
- 涉及：`decoder.h/.cpp`、`py_ascend_decoder_bind.*`。

### P3. 周期性重建解码器（评估中，中风险）
- 目标：长跑多路场景回收 VDEC/DVPP 资源，防止 RSS/句柄缓慢增长。
- 方案：参考 jetson `rebuild_interval`，仅在**关键帧且解码队列已排空**时重建 codec；默认关闭，env 开启。
- 权衡：重建点若处理不当会丢帧；当前 README 记录 RSS 长跑稳定，尚未观察到必须回收的泄漏，故优先级中。
- 验证：2h soak 的 RSS/句柄曲线；重建前后出帧连续、无花屏。
- 涉及：`decoder.h/.cpp`。

### P4. 稀疏解码的延迟优化（计划中）
- 目标：在降负载同时改善“最新帧新鲜度”。当前 tail 集中在 GOP 前段，GOP 尾部可能变旧。
- 进展：**全解/密集模式的 worker 限速已改为固定到期节拍（D8，`fceed6f`）**；稀疏模式（`decode_mode=2`）仍关闭 worker 限速，未做 deadline pacing。
- 方案候选：
  1. 引入 deadline pacing（对齐 sophon `PY_VIDEODEC_PACE_SPARSE`），稳定输出目标 fps、避免突发补帧；
  2. 结合目标 fps 与 GOP，动态选择 `sparse_tail` 或“每 N 包送 1 包 + 周期性关键帧锚定”的混合策略。
- 权衡：本质是“少解 vs 新鲜度”的取舍，需按业务帧率/延迟要求调参。
- 验证：端到端延迟（画面水印时间 vs 保存时刻）与 VDEC 帧率对比。
- 涉及：`decoder.cpp`、`py_ascend_decoder_bind.cpp`。

### P5. 容量 / 延迟探针工具（部分完成）
- 目标：补齐容量与延迟的可观测性，指导参数选择。
- 已完成：移植 sophon 容量探针为 `test/probe_ascend_capacity.py`（`info`/`latency`/`capacity`/`latency-frames`，含 `npu-smi` VDEC 采样）与 `test/decoder_utils.py`（`open_many` 并行开流 + 按 device 自动分配 `channel_id`）。
- 待移植：`--watch`/`--watch-all` 定时存帧目测延迟、`--worker-fps` 变体与更完整的码流指纹能力探测。
- 验证：探针能稳定跑 N 路并输出每路 fps/延迟/RSS。

### P6. 软解路径优化（暂缓）
- 软解已由 `skip_frame`（`decode_mode=1/2`）降低负载；在硬解为主的生产场景优先级低。

> 建议落地顺序：P1 → P4 → P2 → P3 → P5。每项单独提交，附实测数据。

---

## 3. 已知问题（非本轮优化引入）

- **同进程先后创建多个解码器、且都用默认 `channel_id=0`** 时，前一个 `release()` 偶发等 `eos_sema` 超时（日志 `Decode sem_timewait = -1`），后一个释放可能卡顿。单实例或**每路分配不同 `channel_id`** 时正常。
  - 规避：多路务必显式分配互不相同的 `channel_id`（见 README「多路（~60 路）」）。
  - 后续：可在 `release()` 前先 drain/flush，或延迟销毁 channel（评估中）。
- 稀疏解码在极低 `sparse_tail`（尤其 0）下，最新帧新鲜度受 GOP 影响；低延迟优先请用全解或较大 tail。

---

## 4. 提交规范（Git conventions）

采用 **Conventional Commits**（中文描述），**一次提交一个意图**，精确 `git add`：

- 提交类型：`feat`（新功能）/ `fix`（缺陷修复）/ `perf`（性能优化）/ `refactor`（重构）/ `docs`（文档）/ `chore`（杂项）/ `build`（构建）/ `test`（测试）。
- 格式：`type(scope): 简明中文摘要`，正文用要点说明「为什么改 / 改了什么 / 怎么验证」。
- scope 常用：`decoder`、`py`、`cli`、`probe`、`build`、`docs`。
- 粒度示例：
  - `build` 脚本与构建前缀单独提交；
  - 解码核心行为（出帧完整性 / 稀疏解码）单独提交；
  - 文档（本文件、README）单独提交。
- 不提交构建产物（`build/`、`temp/` 已在 `.gitignore`）。
- 提交前自检：编译通过 + 本文「验证命令」相关项实测通过。

---

## 5. 验证命令速查

```bash
# 构建（本机用仓库内的昇腾 FFmpeg 产物）
export PKG_CONFIG_PATH="$PWD/temp/ffmpeg/build/ffmpeg-ascend/lib/pkgconfig"
bash build.sh cli
ASCEND_FFMPEG_PREFIX="$PWD/temp/ffmpeg/build/ffmpeg-ascend" bash build.sh py

# 运行时库路径（ASCEND_TOOLKIT_HOME 默认 /usr/local/Ascend/ascend-toolkit/latest）
ASCEND_TOOLKIT_HOME="${ASCEND_TOOLKIT_HOME:-/usr/local/Ascend/ascend-toolkit/latest}"
export LD_LIBRARY_PATH="$PWD/temp/ffmpeg/build/ffmpeg-ascend/lib:\
${ASCEND_TOOLKIT_HOME}/lib64:\
${ASCEND_TOOLKIT_HOME}/runtime/lib64:${LD_LIBRARY_PATH:-}"

# 全解（出帧完整性）
./build/ascend_decoder -i sample.mp4 --hw -f 0 -n 0 -o /tmp/out

# 稀疏解码（降载）
./build/ascend_decoder -i sample.mp4 --hw --decode-mode 2 --sparse-tail 5 -f 1 -o /tmp/out
./build/ascend_decoder -i sample.mp4 --hw --keyframe-only -f 1 -o /tmp/out

# 软解
./build/ascend_decoder -i sample.mp4 --sw -f 0 -n 0 -o /tmp/out
```

期望：全解帧数与 `ffprobe -count_frames` 一致；稀疏为“关键帧数 ×（1+tail）”；无花屏、无丢包。

---

## 6. 容量实测记录（target_fps=2，三档模式）

> 完整测试报告（范围/环境/命令/失败与异常/未覆盖项/结论）见
> [`test-report-fps2-capacity.md`](test-report-fps2-capacity.md)，脱敏证据见
> [`test-evidence/capacity-fps2-results.txt`](test-evidence/capacity-fps2-results.txt)。

环境：310P3 ×3（device 0/1/2），源为真实 H.265 1920x1080@25fps（GOP≈1s），
`py_ascend_decoder`，每路唯一 `channel_id`，阶梯“开一路保一路”（不释放），
每档测 5–8s 各流出帧。工具：`test/capacity_modes.py`。

### 6.1 三档模式 @ 目标 79 路（源集合 = 5 LAN 频道 + 11 WAN 频道）

| 模式 | 活跃 | 硬解 | 软解回退 | 稳定(≥1fps) | 平均fps | 单路解码负载 |
|------|------|------|----------|-------------|---------|--------------|
| `decode_mode=0` 全解 | 77 | 74 | 3 | 77 | 2.25 | 25fps（全量） |
| `decode_mode=1` I/P  | 77 | 74 | 3 | 77 | 2.19 | 25fps（插件忽略 skip_frame，等同全解） |
| `decode_mode=2` 稀疏 | 77 | 74 | 3 | 77 | 3.23 | ~3fps（关键帧+tail） |

**结论**：现有源下三档**并发最大路数相同（≈77 活跃）**，受**源端 RTSP 会话上限**约束，
而非解码模式。mode1 与 mode0 等价；mode2 单路 VDEC/D2H 负载约为全解的 1/8，NPU 余量更大。

> 表中 3 路软解回退并非芯片差异：为历史被强杀测试进程**泄漏了 device1 的低位 channel
> 0/1/2**。改用 `--channel-base 100` 复测同一场景为 **79 活跃 / 79 硬解 / 0 回退 / 0 错误**
> （dev0 27、dev1 26、dev2 26）。

### 6.2 源端会话上限（决定上限的因素）

- 16 条真实 URL（11 WAN + 5 LAN）复用：约 36–38 路后 WAN NVR 返回 `SETUP 500`。
- 单条 LAN 频道复用（同一 NVR）：约 58 路（该 NVR 总并发上限）。
- 5 LAN + 11 WAN 混合到 79 路：77 活跃（LAN ~58 + WAN ~21），再高源端报错。
- 要测“纯 NPU 上限”需本地重推流（当前环境无 mediamtx/RTSP 服务，未做）。

### 6.3 每芯片容量与芯片差异

三颗均为 **Ascend 310P3**，但属于**两张卡**：

- `device 0/1` = **Atlas 300I Duo**（单卡 2×310P3，约 44GB/芯片）
- `device 2` = **Atlas 300V**（单卡单 310P3，约 21GB）

实测（target_fps=2、1080p25 H.265、干净 channel）：

- 单芯片 `dev0`：可同时保持 **72 路硬解**（受源会话上限 ~77 限制，未到芯片上限）。
- 3 芯片 79 路：**79/79 全部硬解**（dev0 27 / dev1 26 / dev2 26），0 回退、0 错误。
- 此前的“dev1 固定 3 路回退”是**泄漏的 channel 0/1/2**，非芯片差异（见 §6.1 注）。

**官方规格（华为 e.huawei.com 现行页，H.264/H.265 硬件解码吞吐）：**

| 卡 / 芯片 | 解码能力 | 编码能力 |
|-----------|----------|----------|
| Atlas 300I Duo（2×310P3/卡） | 256 路 1080P@30fps（或 32 路 4K@60） | 48 路 1080P@30fps |
| Atlas 300V Pro（1×310P3） | 128 路 1080P@30fps（或 16 路 4K@60） | 24 路 1080P@30fps |
| Atlas 300V（1×310P3） | 100 路 1080P@25 / 80 路 1080P@30 / 10 路 4K@60 | 30 路@25 / 24 路@30 |

- 即：**单颗 310P3 官方解码约 128 路 1080P@30fps（Pro SKU）**；两张 Duo 芯片合计 256 路/卡。
- DVPP API 单 device 逻辑通道上限：`VDEC_MAX_CHN_NUM = 256`（`hi_dvpp_vdec.h`）。
- 按官方换算本机三芯理论解码 ≈ 128 + 128 + 80 ≈ **336 路 1080P@30fps**（25fps 可更多）；
  当前实际并发仅 ~77，**远未触及芯片上限**，瓶颈是源端 RTSP 会话数。

> 注意：`target_fps=2` 只限制“转码/出帧”速率，mode0 仍按源 25fps 全量解码，容量由解码吞吐决定；
> mode2 稀疏把解码降到 ~3fps，可显著提高可达路数（此时受源/通道上限约束）。

### 6.4 注意事项

- 3 路软解回退为高并发同时初始化的瞬时 VDEC/DVPP 资源竞争（Auto 回退），非模式差异；
  错峰启动或加大重试可减少。
- 稀疏模式帧按 GOP 突发到达；已在 py 侧对稀疏模式关闭 worker 限速（否则 GOP≈1s 时被砍到 ~1fps），
  现稳定 ≥target_fps。
- `target_fps=2` 指**出帧速率**；高负载下是否实时（无积压）需另测端到端延迟。
- 复现：
  ```bash
  for m in 0 1 2; do
    python3 test/capacity_modes.py --urls-file temp/rtsp_url --mode $m \
      --target-fps 2 --devices 0,1,2 --levels 12,24,36,48 --measure 6
  done
  ```
