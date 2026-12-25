# 诊断日志与分析

CLI 和 Python 模块共用一套 JSONL 诊断日志（`include/log.hpp` + `src/log.cpp`，解码核心埋点 +
调用方合并输出），默认完全关闭（关闭时 `DecodeTrace` 为 `nullptr`，调用点仅一次判空）。
使用方法与构建见 [USAGE.md](USAGE.md)，常见故障排查见 [TROUBLESHOOTING.md](TROUBLESHOOTING.md)。

## 环境变量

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

## 字段口径

- **帧标识**：`kind=frame`、`inst/pid`、`seq`、`pts/pts_ms`、`type`（I/P/B/S）、`key`、
  `pkt_size`、`epoch`（流重置/重连计数）。
- **时间与延迟**：`arr_wall_ms`（包到达墙钟）、`demux_wait_ms`、`pkt_iat_ms`、`pkt_delta_ms`、
  `pkt_jitter_ms`、`send_to_recv_ms`、`decode_call_ms`、`loop_ms`、`conv_ms/conv_path`
  （昇腾当前为 `sws`/`none`）、`encode_ms/write_ms/save_ms`（CLI）、`local_e2e_ms`、
  `slot_age_ms`、`consumer_wait_ms`。
- **网络/播放进度**：`pkt_drift_ms`、`dec_drift_ms`、`decoded_media_rate`
  （直播流用，1.0=跟上实时；绝对偏移无意义，看是否持续增长/小于 1）。
- **挤压与背压**：`inflight/inflight_max`（近似已送包-已收帧，昇腾异步 VDEC 正常约 1~2，
  以本机稳态为准）、`send_eagain`、`pkt_gap`（>max(2×帧间隔,100ms) 的间隔计数）、
  `pts_map_miss`、`sparse_dropped`、`pacing_skip`、`pacing_late_reset`（落后超过一个周期后
  重新对齐到期时刻）、`key_filtered`、各类 `*_fps`、`in`/`drop` 计数。
- **消费端**：`consumer_calls`、`consumer_missed_frames`、`consumer_seq_gap_max`、
  `slot_age_ms`、`consumer_wait_ms`。
- **上下文**：`src`（已脱敏 `***@`）、`decoder`（如 `h264_visionsdk`/`h265_visionsdk`/`h264`）、
  `hw`、`channel_id`（VDEC 通道号，多路排查用）、`decode_mode`、`target_fps`、
  `sparse_tail`、`cpu_pct`（进程级）、`gop_ms`、`reconnect`。

设备侧利用率不在日志内：昇腾用
`npu-smi info -t usages -i <NPU ID> -c <Chip ID>` 看 `DVPP VDEC Usage Rate(%)`
（注意 `-i` 是 NPU ID 而非 `device_id`，用 `npu-smi info -m` 映射；`AICore(%)` 不反映
VDEC 解码负载），详见 [TROUBLESHOOTING.md](TROUBLESHOOTING.md) 7.2。

## 判定速查

1. `demux_wait` 尖峰/明显大于正常帧间隔（实时流正常约等帧间隔，25fps≈40ms）、
   `pkt_iat` p95/max 大、`pkt_gap` 多；`inflight` 稳定、`send_to_recv` 稳定、
   `npu-smi` VDEC 利用率空闲 → **网络/源端**。
2. `demux_wait` 低、`dec_drift` 持续增长、`decoded_media_rate < 1`；`inflight` 升高、
   `send_eagain` 增加、`send_to_recv` 增长；`npu-smi` `DVPP VDEC Usage Rate` 接近 100%
   → **硬件解码来不及**。
3. `conv_ms/loop_ms` 高、`pacing_skip` 高、CPU 高；`npu-smi` VDEC 利用率不高 →
   **本地转换/worker 瓶颈**（`inflight` 随后也会升高，别误判成解码慢）。
4. `consumer_seq_gap_max > 1` 持续而 `slot_age_ms` 小 →
   **消费端慢但最新帧语义已吸收（丢旧帧）**；`slot_age_ms` 高先查 worker 发布频率、
   `target_fps`、调度/锁，不要直接归因消费端。
5. `decode_mode=2` + `gop_ms`/`slot_age` 呈 GOP 周期、`dec_drift` 稳定 →
   **稀疏/GOP 固定延迟**。
6. `hw=false` → **回退软解**（看 `decoder` 是否 `h264`/`hevc`；此时 `npu-smi` VDEC
   利用率为 0 属正常）。
7. 所有本地指标正常但 OSD 端到端仍高且稳定 → **摄像头/NVR 编码缓冲或 GOP**
   （需源侧配合；本日志的 `local_e2e_ms` 不包含摄像头→应用前的延迟）。

## 离线分析

用仓库 skill [`skills/decoder-log-analysis`](../skills/decoder-log-analysis/SKILL.md) 与脚本
生成报告草稿（仅依赖 Python 3 标准库）：

```bash
python3 skills/decoder-log-analysis/scripts/analyze_decoder_log.py \
  /tmp/dec_frames.jsonl [--app-log /path/app.log] \
  [--focus-inst 0] [--top 10] [--stall-ms 200] -o /tmp/report.md

# 脚本自测
python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py
```
