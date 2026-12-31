---
name: nvr-verify-stage-a
description: '执行现场视频解码全路同步卡顿的源端/NVR 侧基线取证（NVR 验证流程阶段 A）：保持业务不变，30~60 分钟同步采集 ASCEND_DEC_LOG、业务日志、RTSP tcpdump、ss/nstat/NIC 快照并抓到至少 2 次停顿事件。触发于已有现场日志指向源端/NVR 停顿后需要采集原始证据；不适用于阶段 B 离线归因、阶段 C 对照实验、纯日志分析或没有业务进程的空载测试。'
---

# nvr-verify-stage-a

> 上位总纲：`dev-mode`。本 skill 与总纲冲突时，以总纲为准。

## 适用范围

- 已有现场解码诊断日志/业务日志，迹象指向**源端/NVR 停顿**（例如多路同秒 `demux_wait_ms` / `pkt_iat_ms` / `pkt_delta_ms` 尖峰、全路出图间隔 >2 s）；
- 需要在现场 AI 盒子上执行 **源端/NVR 验证流程阶段 A：基线复现 + 同步取证**；
- 业务进程正在运行，且能在采集期间保持业务、NVR、算法、遥测/上传等配置不变；
- 典型触发：用户要求“开始阶段 A”“按阶段 A 抓现场证据”“做源端/NVR 基线取证”等。

## 不适用场景

- 阶段 B 离线归因/报告（`dec.jsonl` + pcap + ss/nstat 分类/排除项）——用 `decoder-log-analysis` 或另行分析；
- 阶段 C 对照实验（拆两套源/降到 ~23 路、停业务后独立解码器 47 路、业务负载剥离、第二客户端/交换机镜像）；
- 业务进程未运行/无法保持原状态（那是空载测试，不是基线）；
- 没有权限且无法获取管理员镜像抓包时要求“完整取证”——只能降级采集 `ss`/`nstat` 并标注证据不完整；
- 纯日志统计、日志采集实现或没有诊断字段的普通文本日志。

## 核心模型

阶段 A 只有三件事：**保持业务原样 + 同步采集四类证据 + 记录 ≥2 次停顿事件**。

四类证据（同一时间轴）：

| 证据 | 内容 | 目的（供阶段 B） |
|---|---|---|
| 解码诊断日志 | `$DEC_LOG` 新增窗口（起止行数/时间） | 停顿秒的 `demux_wait`/`pkt_iat`/`pkt_delta`/`pkt_fps` 基准 |
| 业务日志 | `decoder.py:478` >1s/2s、`解码FPS概要`、`解码出图间隔`、30 s 报告、MQTT type=1 发布时刻 | 停顿影响路数；区分每 60 s 遥测抖动 |
| 客户端协议栈/NIC | 每秒 `ss -tinH dst <NVR_IP>`、`ip -s link`、`/proc/net/dev`；每 5 秒 `nstat -az`、`top`；前后 `ethtool -S` | Recv-Q/bytes_received/lastrcv/retrans/rto/cwnd；TCP 重传/超时；NIC 错包/丢包 |
| 抓包 | `tcpdump` 只抓 `host <NVR_IP> and tcp port 554`，`-s 192` 控制体积，按 5 min 轮转 | 每秒 NVR→客户端 payload、重传/dup ACK/零窗口；区分源端没发/网络丢包 |

约束与口径：

- **只采集不改动**：不发信号给业务进程、不改 NVR/编码/遥测/上传/并发、不重启设备；实验期间发生的运维/平台动作记录在 `A_events.md`。
- **客户端同一时钟**：`dec.jsonl`、`ss`、`tcpdump` 在同一主机；如用 NVR 日志需先记录 NVR 与客户端时钟偏差，或用停顿首尾包突发签名对齐。现场若 `NTP 时间同步跳过`，不要硬按 NVR 时间戳对齐。
- **退出条件**：至少 **2 次** 多路同秒停顿事件；不足时延长时长/换时段重采，不把 0~1 次事件当结论。
- **脱敏**：RTSP URL/pcap 属敏感数据，只放临时验证目录（`temp/` 已 gitignore），验证后按约定清理；不写凭据/账号/内网地址到报告或提交。

## 执行流程

### 1. 前置确认（在 AI 盒子、仓库根目录）

1. 确认业务进程在运行并定位解码诊断日志、业务日志：
   ```bash
   PID=$(pgrep -f 'main\.py' | head -1)
   DEC_LOG=$(tr '\0' '\n' < /proc/$PID/environ | sed -n 's/^ASCEND_DEC_LOG_FILE=//p')
   [ -n "$DEC_LOG" ] && [ "${DEC_LOG#/}" = "$DEC_LOG" ] && \
     DEC_LOG="$(readlink /proc/$PID/cwd)/$DEC_LOG"
   APP_LOG=<现场业务日志路径>
   ```
   若取不到日志或业务未运行，先与用户确认并停在此步；不要伪造采集。
2. 确认 47 路共用源主机唯一，出口网卡可解析（脚本可自动推导，失败会提示）：
   ```bash
   # 从 dec.jsonl 的 summary.src 解析唯一 host（示例，脚本内已做）
   NVR_IP=<唯一源主机IP>; IFACE=$(ip -o route get "$NVR_IP" | awk '{for(i=1;i<=NF;i++) if($i=="dev"){print $(i+1); exit}}')
   ```
   若源主机不唯一/为空，不要擅自选第一个；向用户确认 `--nvr-ip`。
3. 检查权限/工具/时间/磁盘：
   ```bash
   date -Ins; timedatectl 2>/dev/null | head -5
   df -h /tmp . 2>/dev/null; nproc
   for c in tcpdump ss nstat ip ethtool top; do printf '%-8s' "$c"; command -v "$c" || echo "(缺失)"; done
   sudo -n true 2>&1 | head -1
   ```
   - 无免密 `sudo`：让现场先 `sudo -v`；仍不行则让网络管理员提供交换机镜像 pcap，或脚本加 `--skip-tcpdump` 并在 `A_env/A_pcap_missing.txt` 标注降级。
   - 磁盘需容纳 `-s 192` 轮转 pcap（30 min 约数百 MB~1 GB 量级）及每秒 ss 日志；不足则缩短时长/增大轮转频率。

### 2. 执行阶段 A

先用 `--dry-run` 校验参数与解析结果（不启动采集）：

```bash
bash skills/nvr-verify-stage-a/scripts/collect_stage_a.sh \
  --dec-log "$DEC_LOG" --app-log "$APP_LOG" \
  --nvr-ip "$NVR_IP" --iface "$IFACE" \
  --duration 1800 --outdir temp/test1/verify_$(date +%Y%m%d_%H%M%S) \
  --dry-run
```

确认无误后去掉 `--dry-run`，在 `tmux`/`screen`（避免终端断开丢后台进程）运行：

```bash
bash skills/nvr-verify-stage-a/scripts/collect_stage_a.sh \
  --dec-log "$DEC_LOG" --app-log "$APP_LOG" \
  --nvr-ip "$NVR_IP" --iface "$IFACE" \
  --duration 1800 --outdir temp/test1/verify_$(date +%Y%m%d_%H%M%S)
```

脚本自动完成：目录/元数据、`dec_start_lines`、`A_events.md` 模板、`tcpdump`、每秒 `ss`/NIC/netdev、每 5 s `nstat`/`top`、前后 `ethtool`、Ctrl+C/到点封存 `A_manifest.txt`。

运行期间（另开终端或由用户执行）盯业务日志并记录事件：

```bash
tail -F "$APP_LOG" | grep --line-buffered -E \
  '超过告警阈值|超过预警阈值|解码FPS概要|解码出图间隔|解码概要|已发布.*type.*1'
```

- 每次停顿写入 `$DIR/A_events.md`：`T_start–T_end`、影响路数（x/47）、是否多路同秒、同时段平台/运维动作（其他客户端/回放/导出/遥测）。
- 遥测发布时刻的 ~0.3 s 短抖动单独标记，不要与多路同秒 2~5 s 停顿混算。
- 达到 ≥2 次停顿可 Ctrl+C 提前结束（脚本封存产物）；不足则延长时长/换时段重采。

### 3. 封存与自检

脚本退出后检查：

```bash
DIR=<脚本输出的产物目录>
cat "$DIR/A_manifest.txt"
ls -lh "$DIR"
cat "$DIR/dec_start_lines.txt" "$DIR/dec_end_lines.txt"
```

自检必须通过：`A_events.md` ≥2 次事件；`A_rtsp_*.pcap` 覆盖所有停顿秒；`A_ss.log` 等采样非空；`dec` 行数有增长；无配置改动；无敏感数据进入版本控制。

### 4. 交接给阶段 B

阶段 A **不做归因分类**。向阶段 B 交付：`$DIR` 路径、事件表、pcap 文件、`dec.jsonl` 起止偏移、降级记录（若有）。后续按判定矩阵（源端没发 / 网络丢包 / 本机不读 / 源端跳帧）分析，以及阶段 C 对照实验。

## 脚本与参考

| 路径 | 用途 |
|---|---|
| `scripts/collect_stage_a.sh` | 阶段 A 一键采集（参数校验、推导源主机/网卡、抓包、采样、封存、`--dry-run`） |
| `scripts/sample_net.sh` | 每秒 `ss`/NIC/netdev + 每 5 s `nstat`/`top` 采样器（由主脚本调用） |
| `references/stage-a-commands.md` | 手工命令、参数解析、产物口径、阶段 A 完成判定与交接 |
| `templates/stage_a_events.md` | `A_events.md` 事件记录模板 |

## 验证方式

- 语法/参数校验：
  ```bash
  bash -n skills/nvr-verify-stage-a/scripts/collect_stage_a.sh
  sh -n skills/nvr-verify-stage-a/scripts/sample_net.sh
  bash skills/nvr-verify-stage-a/scripts/collect_stage_a.sh --dec-log temp/test1/dec.jsonl \
    --app-log temp/test1/inference0 --nvr-ip <IP> --iface <IFACE> --dry-run
  ```
- 现场实跑后核对 `A_manifest.txt`：文件清单、pcap 数量、事件数、dec 起止行数；
- 未实际执行采集不得声称“阶段 A 已通过”；无 root/无抓包时按降级记录写 INCOMPLETE 并说明缺口。

## 项目适配

| 项 | 本项目口径 |
|---|---|
| 诊断日志 | `ASCEND_DEC_LOG=summary|frames` 生成的 JSONL（`temp/test1/dec.jsonl` 等）；字段口径见 `skills/decoder-log-analysis/` |
| 业务日志 | 现场 `inference0` 类日志；关注 `decoder.py:478`（>1 s 预警 / >2 s 告警）、`pipeline.py:834` 附近 `解码FPS概要`、`解码出图间隔`、MQTT type=1 遥测 |
| 源主机 | `dec.jsonl` `summary.src` 的 RTSP host；47 路应为同一 host |
| 默认产物目录 | `temp/test1/verify_<YYYYmmdd_HHMMSS>/`（`temp/` 在 `.gitignore`，不入库） |
| 权限降级 | 无免密 sudo：先 `sudo -v`；否则管理员镜像 pcap 或 `--skip-tcpdump` 并标注证据不完整 |
| 敏感数据 | 原始 pcap、RTSP URL/账号、内网地址；报告/提交只写脱敏统计，验证后按约定清理 |
| 易误判字段 | 本版本 `get_error` 可能是 `display_fps` 跳帧误计，不可当 VDEC 错误用于源端判定 |

## 检查表

- [ ] 业务进程保持运行，未修改业务/NVR/算法/遥测/上传配置
- [ ] `dec.jsonl` 路径与采集起点/终点行数已记录，阶段 A 有新增窗口
- [ ] 47 路源主机唯一，出口网卡正确；多个源主机已向用户确认
- [ ] `A_events.md` 至少记录 2 次停顿（T_start/T_end、路数、是否多路同秒、平台动作）
- [ ] `A_rtsp_*.pcap` 覆盖所有停顿秒；无 pcap 时已记录降级原因并补管理员镜像
- [ ] `A_ss.log`、`A_nic.log`、`A_netdev.log`、`A_nstat.log`、`A_cpu.log` 有数据或已记录工具缺失
- [ ] 产物在 `temp/` 临时目录、权限收紧、未入库、无凭据/内网地址泄露
- [ ] 阶段 A 未给出源端/网络归因结论（交阶段 B），交接路径清晰
