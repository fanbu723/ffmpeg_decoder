# 阶段 A 命令参考与现场口径

> 对应流程：源端/NVR 侧验证 **阶段 A：基线复现 + 同步取证**。
> 优先使用 `scripts/collect_stage_a.sh` 一键执行；脚本不可用/受限权限时用本文的手工命令。
> 本文件不写死内网 IP、RTSP 凭据、个人绝对路径；现场用 `<NVR_IP>` / `<IFACE>` 等占位。

## 1. 解析现场参数

```bash
# 1) 业务进程与解码诊断日志（ASCEND_DEC_LOG_FILE 可能是相对路径）
PID=$(pgrep -f 'main\.py' | head -1)
DEC_LOG=$(tr '\0' '\n' < /proc/$PID/environ 2>/dev/null | sed -n 's/^ASCEND_DEC_LOG_FILE=//p')
[ -n "$DEC_LOG" ] && [ "${DEC_LOG#/}" = "$DEC_LOG" ] && \
  DEC_LOG="$(readlink /proc/$PID/cwd)/$DEC_LOG"
# 若为空或路径不对，手工填：DEC_LOG=<实际 dec.jsonl 路径>

# 2) 业务日志路径（手工填实际路径）
APP_LOG=<现场业务日志路径，例如 inference0>

# 3) 从 dec.jsonl summary.src 解析 47 路共用的唯一 RTSP 源主机
NVR_IP=$(python3 - "$DEC_LOG" <<'PY'
import json, sys, urllib.parse
hosts = set()
for line in open(sys.argv[1], encoding="utf-8", errors="ignore"):
    try:
        r = json.loads(line)
    except Exception:
        continue
    if r.get("kind") == "summary":
        src = r.get("src", "")
        if src.startswith("rtsp://"):
            hosts.add(urllib.parse.urlsplit(src).hostname)
if len(hosts) == 1:
    print(next(iter(hosts)))
PY
)
# 多源或为空时停止，手工指定唯一源主机：NVR_IP=<统一源主机 IP>

# 4) 出口网卡
IFACE=$(ip -o route get "$NVR_IP" | awk '{for(i=1;i<=NF;i++) if($i=="dev"){print $(i+1); exit}}')

# 5) 产物目录（temp/ 已 gitignore）
DIR=temp/test1/verify_$(date +%Y%m%d_%H%M%S)
mkdir -p "$DIR" && chmod 700 "$DIR"
```

前置检查：

```bash
date -Ins; timedatectl 2>/dev/null | head -5; chronyc tracking 2>/dev/null | head -8
df -h /tmp /data . 2>/dev/null; nproc
for c in tcpdump ss nstat ip ethtool nproc top tshark; do
  printf '%-8s' "$c"; command -v "$c" || echo "(缺失)"
done
sudo -n true 2>&1 | head -1   # 无免密 sudo 时先执行 sudo -v，或让管理员镜像抓包
```

- 现场日志出现过 `NTP 时间同步跳过`：客户端 `dec.jsonl`/`ss`/`tcpdump` 共用本机时钟可直接对齐；
  NVR 侧日志需先记录双方时钟偏差（或按停顿前后首尾包突发签名对齐），不要硬对时间戳。
- 修改任何 NVR/业务配置前必须记录原值并具备回滚方案；阶段 A **禁止**修改配置/停业务。

## 2. 手工采集命令（与 `collect_stage_a.sh` 等价）

```bash
# 起点
{ date -Ins; wc -l "$DEC_LOG"; } > "$DIR/dec_start_lines.txt"
{ date -Ins; sudo ethtool -S "$IFACE"; } > "$DIR/A_ethtool_before.txt" 2>&1 || \
  echo "ethtool unavailable" > "$DIR/A_ethtool_before.txt"

# 抓包：30 min，6×5min 滚动，只抓源主机 :554 TCP，-s 192 控制体积
sudo timeout 1800 tcpdump -i "$IFACE" -n -s 192 -G 300 -W 6 \
  -w "$DIR/A_rtsp_%Y%m%d_%H%M%S.pcap" \
  "host $NVR_IP and tcp port 554" > "$DIR/tcpdumpA.log" 2>&1 &
CAP_PID=$!

# 每秒 ss/NIC/netdev + 每5秒 nstat/top（等价采样脚本：skills/nvr-verify-stage-a/scripts/sample_net.sh）
nohup skills/nvr-verify-stage-a/scripts/sample_net.sh "$NVR_IP" "$IFACE" "$DIR" >/dev/null 2>&1 &
SAMP_PID=$!

# 事件记录模板（脚本自动复制 templates/stage_a_events.md）
# 运行期间另开终端观察业务日志：
#   tail -F "$APP_LOG" | grep --line-buffered -E \
#     '超过告警阈值|超过预警阈值|解码FPS概要|解码出图间隔|解码概要|已发布.*type.*1'

# 结束（正常到点或 Ctrl+C 提前）
{ date -Ins; sudo ethtool -S "$IFACE"; } > "$DIR/A_ethtool_after.txt" 2>&1 || true
{ date -Ins; wc -l "$DEC_LOG"; } > "$DIR/dec_end_lines.txt"
kill "$SAMP_PID" 2>/dev/null || true
# 抓包由 timeout 自动结束；提前结束用：
# sudo pkill -INT -f 'tcpdump .*A_rtsp_'; sleep 1; kill "$CAP_PID" 2>/dev/null || true
ls -lh "$DIR"
```

无 root/无 tcpdump 时：不要把空 pcap 当已覆盖；在 `A_pcap_missing.txt`/`A_env.txt` 记录降级原因，
并请网络管理员提供同时间段交换机镜像 pcap 或 NVR 侧抓包；否则阶段 A 结论只能标记 INCOMPLETE。

## 3. 产物与含义

| 文件 | 来源 | 用途（阶段 B 对齐） |
|---|---|---|
| `dec_start_lines.txt` / `dec_end_lines.txt` | 采集起止行数 | 确认 `dec.jsonl` 新增窗口，只分析阶段 A 增量 |
| `A_rtsp_*.pcap` | tcpdump | 每秒 NVR→客户端 TCP payload、重传/dup ACK/零窗口；区分源端没发/网络丢包 |
| `A_ss.log` | 每秒 `ss -tinH dst <NVR_IP>` | Recv-Q、bytes_received、lastrcv、retrans、rto、cwnd |
| `A_nic.log` / `A_netdev.log` | 每秒 `ip -s link` / `/proc/net/dev` | 网卡 RX/TX errors/dropped/overrun |
| `A_nstat.log` | 每 5 秒 `nstat -az` | `TcpRetransSegs`、`TCPLostRetransmit`、`TCPTimeouts`、`TCPDSACKRecv` 等增量 |
| `A_cpu.log` | 每 5 秒 top 头部 | 排除本机 CPU/进程异常（含 60 s 遥测尖峰） |
| `A_ethtool_before/after.txt` | `ethtool -S` | 网卡硬件计数差，CRC/pause/drop 等 |
| `A_events.md` | 现场手工记录 | 每次停顿 T_start/T_end、影响路数、是否多路同秒、平台动作 |
| `A_env.txt` / `A_manifest.txt` | 脚本 | 环境/权限/文件清单与采集元数据 |

- 阶段 A **不做分类结论**；不修改 `dec.jsonl`/业务日志内容；不把原始 pcap、RTSP URL 清单提交到仓库。
- `get_error` 字段在本仓库版本中可能是 `display_fps` 跳帧误计，不能当 VDEC 错误用于源端判定。

## 4. 阶段 A 完成判定（交接给阶段 B 前）

- [ ] `A_events.md` 至少 **2 次** 停顿记录（多路同秒 >2 s 出图间隔或 `demux_wait` 尖峰）；
- [ ] `A_rtsp_*.pcap` 覆盖所有停顿秒（检查文件起止时间；若缺失须用管理员镜像补）；
- [ ] `A_ss.log` / `A_nic.log` / `A_netdev.log` 非空；`A_nstat.log`、`A_cpu.log` 有数据（若工具缺失需写明）；
- [ ] `dec_end_lines.txt` 行数 > `dec_start_lines.txt`（确认采集期间日志有新增）；
- [ ] 无业务/NVR 配置改动；采集期间异常动作已记录在 `A_events.md`；
- [ ] 产物在 `temp/...` 临时目录（已忽略），未写入凭据/账号；pcap 保留期限已约定。

交接时只需给阶段 B：`DIR` 路径、事件表、pcap 文件、dec 日志起止偏移；离线分析走
`skills/decoder-log-analysis/` 与阶段 B 流程。
