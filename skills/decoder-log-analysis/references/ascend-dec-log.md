# ASCEND_DEC_LOG 字段与口径

> 本项目适配：`ASCEND_DEC_LOG` 的采集方式、字段含义与经验基线。
> 通用分析流程见 [`../SKILL.md`](../SKILL.md)。字段实现以仓库 `src/log.cpp` 为准，字段变更时同步更新本文件。

## 1. 采集

| 环境变量 | 默认 | 说明 |
|---|---|---|
| `ASCEND_DEC_LOG` | `off` | `off` / `summary`（周期汇总）/ `frames`（逐帧 JSONL + 周期汇总） |
| `ASCEND_DEC_LOG_INTERVAL` | `1.0` | `summary` 周期（秒） |
| `ASCEND_DEC_LOG_SAMPLE` | `1` | `frames` 模式每 N 帧输出一条 `frame`（1=每帧） |
| `ASCEND_DEC_LOG_SLOW_MS` | `0` | 本地端到端慢帧阈值（ms）；>0 时未命中采样也强制输出该帧 |
| `ASCEND_DEC_LOG_FILE` | 空 | 输出文件（追加写）；空=stderr；建议指定文件避免与普通日志交错 |
| `ASCEND_DEC_LOG_MAX_MB` | `0` | 单文件大小上限（MB，可小数）；>0 时达到上限轮转为 `<file>.1`；0=不轮转 |

示例：

```bash
ASCEND_DEC_LOG=summary ASCEND_DEC_LOG_FILE=dec.jsonl \
  ./build/ascend_decoder -i "rtsp://..." -f 2

ASCEND_DEC_LOG=frames ASCEND_DEC_LOG_SAMPLE=10 ASCEND_DEC_LOG_SLOW_MS=200 \
  ASCEND_DEC_LOG_FILE=dec_frames.jsonl \
  PYTHONPATH=$PWD/build python3 app.py
```

注意：
- 输出为追加写；重复运行前先移走旧文件，避免多轮日志混在一起。
- `frames` 同时输出 `summary`；`frame` 行可能被采样，不能按行数算 fps。
- `summary` 记录没有 `epoch`；重连/重置时用 `reconnect`、`reconnect_total` 与时间断档辅助分段，`frame` 记录有 `epoch`。

## 2. 记录形状

### 2.1 通用约定

- `ts_ms` 为墙钟毫秒；`arr_wall_ms` 为包到达墙钟毫秒；耗时字段单位为 ms。
- 字段值 `-1` 表示不适用/未采集；统计字段可为 `null`（该窗口无样本）。
- 统计对象：`{"n":..,"avg":..,"p50":..,"p95":..,"p99":..,"min":..,"max":..}`。
- 每个 `summary` 窗口结束后，窗口计数与统计会清零；带 `*_total` 的字段是累计值，其余计数为当前窗口值。
- 昇腾分支**不采集设备侧利用率**（无 `vpu` 字段）；`DVPP VDEC Usage Rate(%)` 等用 `npu-smi info -t usages -i <NPU ID> -c <Chip ID>` 另行对照（`-i` 是 NPU ID，不是 CANN `device_id`，用 `npu-smi info -m` 映射）。

### 2.2 `summary` 字段

| 分组 | 字段 | 含义 / 用法 |
|---|---|---|
| 身份 | `kind`、`pid`、`inst` | 记录类型、进程号、实例号；分组键为 `(pid, inst)` |
| 时间 | `ts_ms`、`dt_s` | 墙钟时间；本汇总窗口时长（秒） |
| 上下文 | `src`、`prefix`、`decoder`、`hw`、`channel_id`、`decode_mode`、`target_fps`、`sparse_tail`、`live` | 源（账号已脱敏）、日志前缀、解码器名（如 `h264_visionsdk`）、是否硬件解码、VDEC `channel_id`、解码模式、目标帧率、稀疏尾帧、是否直播 |
| 吞吐 | `pkt_fps`、`decoded_fps`、`published_fps`、`saved_fps` | 窗口内每秒包数/解码帧数/发布帧数/保存帧数 |
| 播放进度 | `decoded_media_rate`、`pkt_drift_ms`、`dec_drift_ms` | 直播流媒体速率（1.0=跟上实时）；包漂移、解码漂移（看趋势与速率，绝对偏移无意义；绝对值为 `-1` 表示不适用） |
| 解复用 | `demux_wait_ms`、`pkt_iat_ms`、`pkt_delta_ms`、`pkt_jitter_ms`、`pkt_gap` | 解复用等待、包到达间隔、媒体时间间隔、抖动（统计对象）；`pkt_gap` 为间隔超过 `max(2×帧间隔, 100ms)` 的计数 |
| 解码链路 | `send_to_recv_ms`、`decode_call_ms` | 送包到出帧、单次解码调用耗时（统计对象） |
| 帧完成 | `loop_ms`、`conv_ms`、`encode_ms`、`write_ms`、`save_ms`、`local_e2e_ms` | 循环、转换、编码、落盘、保存、本地端到端耗时（统计对象）；不适用时为 `-1`，汇总为 `null` |
| 在途与背压 | `inflight`、`inflight_max`、`send_eagain`、`send_eagain_total`、`pts_map_miss` | 当前/窗口最大在途、发送 `EAGAIN` 次数（窗口/累计）、PTS 匹配失败次数 |
| 稀疏/过滤 | `sparse_dropped`、`pacing_skip`、`pacing_late_reset`、`key_filtered` | 稀疏丢弃、worker 限速跳过、`pacing_late_reset`（昇腾固定间隔限速，恒 0）、关键帧过滤计数 |
| 转换路径 | `conv_sws` | swscale 转换帧数（昇腾当前仅 swscale 路径） |
| 消费端 | `consumer_calls`、`consumer_missed_frames`、`consumer_seq_gap_max`、`slot_age_ms`、`consumer_wait_ms` | 消费调用次数、遗漏帧数、最大 seq 间隔、最新帧槽年龄、消费等待耗时（统计对象） |
| 重连/编码 | `reconnect`、`reconnect_total`、`gop_ms` | 窗口/累计重连次数；最近 GOP 时长（ms） |
| 硬解阶段 | `vdec_frame_ms`、`vdec_get_wait_ms`、`d2h_ms`、`device_jpeg_ms`、`worker_iter_ms`、`queue_wait_ms`、`d2h_bytes_per_s`、`d2h_gbps` | 硬解各阶段耗时分布与回传带宽；软解时为 `null`/0；`vdec_frame_ms`=送包→worker 产出（含解码+D2H/JPEG+worker），`queue_wait_ms`=worker 产出→`receive_frame` 取走；`d2h_gbps` 为十进制 GB/s（低带宽看 `d2h_bytes_per_s`） |
| 硬解计数 | `send_buf_full_retry`、`send_buf_full_wait_ms`、`send_error`、`get_error`、`get_empty`、`display_skip` | 送包缓冲满重试次数/等待、送包/取帧错误、取帧空等（每次约 100ms）、`need_display=false` 跳帧数 |
| 上下文 | `width`、`height`、`pix_fmt`、`out_width`、`out_height`、`device_id`、`transport`、`device_jpeg`、`device_callback`、`jpeg_quality` | 源分辨率/像素格式、VDEC 输出尺寸、设备号、传输协议、设备侧 JPEG/帧回调配置（回调模式 `d2h_bytes=0`） |
| 漂移统计 | `pkt_drift_stats_ms`、`dec_drift_stats_ms` | 窗口内漂移统计对象；同时保留标量 `pkt_drift_ms`/`dec_drift_ms` |
| 错误 | `error_count`、`error_total`、`last_error`、`last_error_age_ms` | 窗口/累计错误数、最近错误文本与距现在时间 |
| 资源 | `cpu_pct`、`decode_thread_cpu_pct`、`consumer_thread_cpu_pct`、`rss_mb`、`hwm_mb`、`threads`、`fds` | 进程级/解码循环线程/消费线程 CPU%、RSS/HWM、线程数、fd 数；线程级 -1 表示未采样；设备侧利用率用 `npu-smi` 另看 |
| 时间/版本 | `mono_ms`、`schema_v` | CLOCK_MONOTONIC 毫秒（跨进程/多路对齐）；字段集版本（当前 2） |

### 2.3 `frame` 字段

| 分组 | 字段 | 含义 |
|---|---|---|
| 身份/时间 | `kind`、`pid`、`inst`、`epoch`、`seq`、`ts_ms` | 实例号、流重置计数、帧序号（实例内递增）、墙钟时间 |
| 媒体 | `pts`、`pts_ms`、`type`、`key`、`pkt_size` | 帧 PTS、媒体时间（ms）、帧类型 `I/P/B/S...`、是否关键帧、包大小 |
| 到达/解复用 | `arr_wall_ms`、`demux_wait_ms`、`pkt_iat_ms`、`pkt_delta_ms`、`pkt_jitter_ms`、`pkt_drift_ms` | 包到达墙钟、解复用等待、包间隔/媒体间隔/抖动/漂移 |
| 解码 | `send_to_recv_ms`、`decode_call_ms`、`dec_drift_ms`、`since_key_ms`、`inflight`、`pts_map` | 送包到收帧、解码调用、解码漂移、距最近关键帧时间、在途、PTS 匹配是否成功 |
| 调用方 | `loop_ms`、`conv_ms`、`conv_path`、`encode_ms`、`write_ms`、`save_ms` | 循环/转换/转换路径（`sws`/`none`）/编码/落盘/保存 |
| 状态 | `published`、`saved`、`pacing_skip`、`pacing_late_reset`、`key_filtered` | 是否发布到最新帧槽、是否保存、限速与过滤状态 |
| 端到端 | `local_e2e_ms` | 包到达到本帧处理完成（不含摄像头/编码器到应用前延迟） |
| 硬解阶段 | `vdec_frame_ms`、`vdec_get_wait_ms`、`d2h_ms`、`device_jpeg_ms`、`worker_iter_ms`、`queue_wait_ms`、`vdec_queue_len`、`d2h_bytes` | 同 summary 口径，逐帧值；软解为 `-1` |
| 时间/版本 | `mono_ms`、`schema_v` | CLOCK_MONOTONIC 毫秒；字段集版本（当前 2） |

## 3. 口径与常见误判

- 硬解阶段归因：`vdec_frame_ms` 高且 `vdec_get_wait_ms` 高 + `npu-smi` VDEC 高 → 硬件解码慢；`vdec_frame_ms` 高但 `d2h_ms`/`d2h_bytes_per_s` 高 → D2H 回传慢；`device_jpeg_ms` 高 → 设备 JPEGE 慢；`queue_wait_ms`/`vdec_queue_len` 高 → worker/消费侧慢；`send_buf_full_retry` 高 → VDEC 输入缓冲满；`get_empty` 多通常为源端帧不足/停顿或跳帧。
- `d2h_gbps` 为十进制 GB/s（bytes/s÷1e9），固定两位小数在低带宽下可能显示 0.00，以 `d2h_bytes_per_s` 为准。

- `local_e2e_ms` 只覆盖本进程内“包到达 → 帧处理完成”，不包含摄像头/NVR 编码缓冲与传输前段。
- `decoded_media_rate` 仅在直播流、窗口有效且经过一定时间后有值；判断是否落后看是否持续 `<1`，不要看 `dec_drift_ms` 的绝对偏移。
- `inflight` 的“正常值”取决于实现与平台（昇腾异步 VDEC 约 1–2 个子包在途，以本机稳态基线为准）；不要跨项目套用。
- `pts_map=false` 表示包-帧 PTS 匹配失败，延迟归因只能作为推断；关注 `pts_map_miss` 是否持续增加。
- `consumer_seq_gap_max>1` 可能只是消费端读取间隔大于发布间隔，最新帧语义吸收旧帧丢弃；需结合 `slot_age_ms` 与 `consumer_missed_frames` 判断。
- 昇腾日志不含 `vpu` 字段；设备侧解码负载看 `npu-smi info -t usages` 的 `DVPP VDEC Usage Rate(%)`，注意 AICore 利用率不反映 VDEC 负载。
- `cpu_pct` 为进程级（`getrusage`）百分比，不按线程拆分。
- 判定树第 7 条（上游摄像头/NVR 缓冲）不能只靠本日志证明，需源侧配合。

## 4. 读取与分析片段

> 推荐优先运行 `../scripts/analyze_decoder_log.py` 自动生成报告草稿（支持 summary/frames、采样推断、inflight 跳变、demux 尖峰、CPU 尖峰、慢帧 Top-N，以及 `--app-log` 关联应用日志）；以下片段仅作为无脚本环境下的最小解析示例。

以下片段使用 Python 3 标准库；字段名以本文件表格为准。运行前确认输入文件是 JSONL。

```python
import json
from collections import defaultdict

def load_jsonl(path):
    rows, bad = [], 0
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                rec = json.loads(line)
            except json.JSONDecodeError:
                bad += 1
                continue
            if isinstance(rec, dict):
                rows.append(rec)
            else:
                bad += 1
    return rows, bad

rows, bad = load_jsonl("dec.jsonl")
print("records:", len(rows), "bad:", bad)

sessions = defaultdict(list)
for r in rows:
    key = (r.get("pid"), r.get("inst"))
    sessions[key].append(r)

for (pid, inst), items in sessions.items():
    summaries = sorted((r for r in items if r.get("kind") == "summary"),
                       key=lambda r: r.get("ts_ms", 0))
    frames = [r for r in items if r.get("kind") == "frame"]
    if not summaries:
        print(pid, inst, "no summary")
        continue
    last = summaries[-1]
    print(pid, inst, "summary:", len(summaries), "frames:", len(frames),
          "src:", last.get("src"), "hw:", last.get("hw"),
          "mode:", last.get("decode_mode"), "live:", last.get("live"),
          "fps:", last.get("pkt_fps"), "/", last.get("decoded_fps"))
```

```python
# 慢帧 Top-N（有 frame 记录时）
frames = [r for r in rows if r.get("kind") == "frame"]
slow = sorted(
    (r for r in frames if isinstance(r.get("local_e2e_ms"), (int, float))
     and r.get("local_e2e_ms") >= 0),
    key=lambda r: r["local_e2e_ms"], reverse=True)[:10]
for r in slow:
    print("seq", r.get("seq"), "ts", r.get("ts_ms"), "type", r.get("type"),
          "key", r.get("key"), "e2e", r.get("local_e2e_ms"),
          "demux", r.get("demux_wait_ms"), "inflight", r.get("inflight"),
          "loop", r.get("loop_ms"), "conv", r.get("conv_ms"))
```

```python
# 多窗口趋势：每会话前/中/后窗口关键字段
for (pid, inst), items in sessions.items():
    ws = sorted((r for r in items if r.get("kind") == "summary"),
                key=lambda r: r.get("ts_ms", 0))
    if not ws:
        continue
    picks = sorted({0, len(ws) // 2, len(ws) - 1})
    for i in picks:
        w = ws[i]
        print(pid, inst, "w", i, "ts", w.get("ts_ms"),
              "demux_p95", (w.get("demux_wait_ms") or {}).get("p95"),
              "dec_drift", w.get("dec_drift_ms"),
              "rate", w.get("decoded_media_rate"),
              "inflight", w.get("inflight"),
              "e2e_p95", (w.get("local_e2e_ms") or {}).get("p95"),
              "loop_p95", (w.get("loop_ms") or {}).get("p95"))
```

## 5. 判定核对清单

1. 网络/源端：`demux_wait_ms` 尖峰/大于正常帧间隔，`pkt_iat_ms` p95/max 大，`pkt_gap` 多；`inflight` 稳定、`send_to_recv_ms` 稳定、`npu-smi` VDEC 利用率空闲。
2. 硬件解码来不及：`demux_wait_ms` 低，`dec_drift_ms` 持续增长，`decoded_media_rate<1`；`inflight` 升高、`send_eagain` 增加、`send_to_recv_ms` 增长；`npu-smi` `DVPP VDEC Usage Rate(%)` 接近 100%。进一步用 `vdec_frame_ms`/`vdec_get_wait_ms`/`d2h_ms`/`device_jpeg_ms`/`worker_iter_ms`/`queue_wait_ms` 区分硬件解码、D2H、设备 JPEG、worker 排队；`send_buf_full_retry` 高看输入缓冲背压，`get_empty` 多看源端帧不足。
3. 本地转换/worker 瓶颈：`conv_ms`/`loop_ms` 高、`pacing_skip` 高、CPU 高；`npu-smi` VDEC 利用率不高（随后 `inflight` 升高不要误判为解码慢）。
4. 消费端慢：`consumer_seq_gap_max>1` 持续而 `slot_age_ms` 小 → 最新帧语义已吸收丢旧帧；`slot_age_ms` 高先查发布频率、`target_fps`、调度/锁。
5. 稀疏/GOP 固定延迟：`decode_mode=2` + `gop_ms`/`slot_age_ms` 呈 GOP 周期、`dec_drift_ms` 稳定。
6. 软解回退：`hw=false`，看 `decoder` 是否为 `hevc`/`h264` 等软解路径。
7. 上游摄像头/NVR 缓冲：本地指标正常但外部端到端高且稳定；需要源侧数据确认。
