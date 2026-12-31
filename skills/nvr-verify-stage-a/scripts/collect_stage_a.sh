#!/usr/bin/env bash
# =============================================================
# collect_stage_a.sh — 现场源端/NVR 侧验证流程【阶段 A】基线复现 + 同步取证
#
# 阶段 A 只采集、不改变现场配置/不停业务：
#   - 记录 dec.jsonl 起点/终点与业务日志引用；
#   - 抓取与统一源主机 :554 的 TCP 流量（tcpdump，需要 root 或镜像替代）；
#   - 每秒 ss/NIC/netdev，每 5 秒 nstat/top；
#   - 前后 ethtool -S；
#   - 生成事件记录模板 A_events.md，等现场记录 >=2 次停顿。
#
# 用法:
#   collect_stage_a.sh --dec-log <dec.jsonl> --app-log <业务日志> \
#     [--nvr-ip <统一源主机IP>] [--iface <网卡>] \
#     [--duration 1800] [--outdir DIR] [--skip-tcpdump] [--dry-run]
#
# 说明:
#   - --nvr-ip 省略时自动从 dec.jsonl 的 summary.src 解析；必须唯一（多源请手工指定）。
#   - --iface 省略时用 ip route get <NVR_IP> 解析出口网卡。
#   - 默认产物目录 temp/test1/verify_<时间戳>/；pcap 与 URL 属敏感数据，验证后清理。
# =============================================================
set -u

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SAMPLER="$SCRIPT_DIR/sample_net.sh"

usage() {
  cat <<'EOF'
用法:
  collect_stage_a.sh --dec-log <dec.jsonl> --app-log <业务日志> \
    [--nvr-ip <统一源主机IP>] [--iface <网卡>] \
    [--duration 1800] [--outdir DIR] [--skip-tcpdump] [--dry-run]

必填:
  --dec-log FILE    解码诊断日志（ASCEND_DEC_LOG_FILE；记录采集起点/终点行数）
  --app-log FILE    现场业务日志（观察/记录停顿事件用）

可选:
  --nvr-ip IP       47 路统一 RTSP 源主机；省略时从 dec-log 的 summary.src 唯一解析
  --iface IFACE     到源主机的出口网卡；省略时自动 ip route get
  --duration SEC    采集时长，默认 1800（30 分钟）；Ctrl+C 可提前结束并封存
  --outdir DIR      产物目录，默认 temp/test1/verify_<YYYYmmdd_HHMMSS>
  --skip-tcpdump    不执行抓包（无权限且由管理员镜像抓包时使用；证据完整性降级）
  --dry-run         只校验参数/显示解析结果与计划，不启动采集
  -h, --help        显示本帮助

阶段 A 检查（结束前完成）:
  - A_events.md 至少记录 2 次停顿（多路同秒 >2 s 出图间隔或 demux 停顿）
  - A_rtsp_*.pcap 覆盖所有停顿秒
  - A_ss.log / A_nic.log / A_netdev.log / A_nstat.log / A_cpu.log 非空
  - dec.jsonl 在采集期间有新增（dec_start_lines.txt vs dec_end_lines.txt）
EOF
}

DEC_LOG=""
APP_LOG=""
NVR_IP=""
IFACE=""
DURATION=1800
OUTDIR=""
SKIP_TCPDUMP=0
DRY=0

while [ "$#" -gt 0 ]; do
  case "$1" in
    --dec-log)
      [ "$#" -ge 2 ] || { echo "缺少 $1 的参数" >&2; exit 2; }
      DEC_LOG="$2"; shift 2 ;;
    --app-log)
      [ "$#" -ge 2 ] || { echo "缺少 $1 的参数" >&2; exit 2; }
      APP_LOG="$2"; shift 2 ;;
    --nvr-ip)
      [ "$#" -ge 2 ] || { echo "缺少 $1 的参数" >&2; exit 2; }
      NVR_IP="$2"; shift 2 ;;
    --iface)
      [ "$#" -ge 2 ] || { echo "缺少 $1 的参数" >&2; exit 2; }
      IFACE="$2"; shift 2 ;;
    --duration)
      [ "$#" -ge 2 ] || { echo "缺少 $1 的参数" >&2; exit 2; }
      DURATION="$2"; shift 2 ;;
    --outdir)
      [ "$#" -ge 2 ] || { echo "缺少 $1 的参数" >&2; exit 2; }
      OUTDIR="$2"; shift 2 ;;
    --skip-tcpdump) SKIP_TCPDUMP=1; shift ;;
    --dry-run) DRY=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "未知参数: $1" >&2; usage >&2; exit 2 ;;
  esac
done

[ -n "$DEC_LOG" ] || { echo "缺少必填 --dec-log" >&2; usage >&2; exit 2; }
[ -n "$APP_LOG" ] || { echo "缺少必填 --app-log" >&2; usage >&2; exit 2; }
[ -r "$DEC_LOG" ] || { echo "dec 日志不可读: $DEC_LOG" >&2; exit 2; }
[ -r "$APP_LOG" ] || { echo "业务日志不可读: $APP_LOG" >&2; exit 2; }
case "$DURATION" in
  ''|*[!0-9]*) echo "--duration 需要正整数秒: $DURATION" >&2; exit 2 ;;
esac
[ "$DURATION" -gt 0 ] || { echo "--duration 需 >0" >&2; exit 2; }

# ---- 解析统一源主机（若未指定）----
derive_nvr_ip() {
  python3 - "$DEC_LOG" <<'PY'
import json, sys, urllib.parse
from collections import Counter
hosts = Counter()
for line in open(sys.argv[1], encoding="utf-8", errors="ignore"):
    try:
        r = json.loads(line)
    except Exception:
        continue
    if r.get("kind") != "summary":
        continue
    src = r.get("src", "")
    if not isinstance(src, str) or not src.startswith("rtsp://"):
        continue
    try:
        h = urllib.parse.urlsplit(src).hostname
    except Exception:
        h = None
    if h:
        hosts[h] += 1
if len(hosts) == 1:
    print(next(iter(hosts)))
else:
    sys.stderr.write("[ERROR] dec 日志中 RTSP 源主机不唯一或为空:\n")
    for h, n in hosts.most_common(20):
        sys.stderr.write("  %s (%d windows)\n" % (h, n))
    sys.exit(1)
PY
}

if [ -z "$NVR_IP" ]; then
  if ! command -v python3 >/dev/null 2>&1; then
    echo "未找到 python3，无法自动解析 --nvr-ip；请显式指定 --nvr-ip" >&2
    exit 2
  fi
  NVR_IP=$(derive_nvr_ip) || {
    echo "无法自动解析唯一源主机；请用 --nvr-ip 指定（见上方列表，不在报告中写具体地址）" >&2
    exit 2
  }
  [ -n "$NVR_IP" ] || { echo "自动解析 NVR_IP 为空；请指定 --nvr-ip" >&2; exit 2; }
fi

if [ -z "$IFACE" ]; then
  IFACE=$(ip -o route get "$NVR_IP" 2>/dev/null | awk '{for (i=1; i<=NF; i++) if ($i == "dev") { print $(i+1); exit }}')
fi
[ -n "$IFACE" ] || { echo "无法确定到 $NVR_IP 的出口网卡；请指定 --iface" >&2; exit 2; }

[ -n "$OUTDIR" ] || OUTDIR="temp/test1/verify_$(date +%Y%m%d_%H%M%S)"
DIR="$OUTDIR"

# ---- 工具与权限检查 ----
MISSING=""
for c in ss ip date wc sleep; do
  command -v "$c" >/dev/null 2>&1 || MISSING="$MISSING $c"
done
[ -z "$MISSING" ] || { [ "$DRY" = 1 ] || { echo "缺少必要命令:$MISSING" >&2; exit 2; }; }

HAS_NSTAT=0; command -v nstat >/dev/null 2>&1 && HAS_NSTAT=1
HAS_TOP=0;   command -v top   >/dev/null 2>&1 && HAS_TOP=1
HAS_ETHTOOL=0; command -v ethtool >/dev/null 2>&1 && HAS_ETHTOOL=1
HAS_TCPDUMP=0; command -v tcpdump >/dev/null 2>&1 && HAS_TCPDUMP=1
HAS_PKILL=0; command -v pkill >/dev/null 2>&1 && HAS_PKILL=1

SUDO=""
CAN_ROOT=0
[ "$(id -u)" -eq 0 ] && CAN_ROOT=1
if [ "$CAN_ROOT" -eq 0 ] && command -v sudo >/dev/null 2>&1 && sudo -n true 2>/dev/null; then
  SUDO="sudo"
  CAN_ROOT=1
fi

TCPDUMP_OK=0
if [ "$SKIP_TCPDUMP" -eq 0 ] && [ "$HAS_TCPDUMP" -eq 1 ] && [ "$CAN_ROOT" -eq 1 ]; then
  TCPDUMP_OK=1
fi

if [ "$DRY" = 1 ]; then
  cat <<EOF
[dry-run] dec_log=$DEC_LOG
[dry-run] app_log=$APP_LOG
[dry-run] nvr_ip=$NVR_IP
[dry-run] iface=$IFACE
[dry-run] duration=${DURATION}s
[dry-run] outdir=$DIR
[dry-run] tools: nstat=$HAS_NSTAT top=$HAS_TOP ethtool=$HAS_ETHTOOL tcpdump=$HAS_TCPDUMP pkill=$HAS_PKILL
[dry-run] can_root=$CAN_ROOT (root 或免密 sudo)
[dry-run] tcpdump_enabled=$([ "$TCPDUMP_OK" -eq 1 ] && echo yes || echo no)$( [ "$SKIP_TCPDUMP" -eq 1 ] && echo " (--skip-tcpdump)" || true)
EOF
if [ "$TCPDUMP_OK" -eq 0 ] && [ "$SKIP_TCPDUMP" -eq 0 ]; then
  cat <<'EOF2'
[dry-run] 注意: 当前无 tcpdump/root；正式运行时将跳过客户端抓包（证据降级）。
          请先 `sudo -v`，或让网络管理员做交换机镜像抓包，或加 --skip-tcpdump 并补充管理员 pcap。
EOF2
fi
cat <<'EOF3'
[dry-run] 校验通过；正式运行时将只采集、不修改业务/NVR 配置。
EOF3
  exit 0
fi

[ -z "$MISSING" ] || { echo "缺少必要命令:$MISSING" >&2; exit 2; }
[ -r "$SAMPLER" ] || { echo "缺少采样脚本: $SAMPLER" >&2; exit 2; }
[ -x "$SAMPLER" ] || chmod +x "$SAMPLER" 2>/dev/null || true

# ---- 建目录（敏感产物收紧权限）----
umask 077
mkdir -p "$DIR" || { echo "无法创建产物目录: $DIR" >&2; exit 2; }
chmod 700 "$DIR" 2>/dev/null || true

if [ "$TCPDUMP_OK" -eq 0 ] && [ "$SKIP_TCPDUMP" -eq 0 ]; then
  echo "[WARN] 无 tcpdump 或无 root（未 sudo -v）；本次将跳过抓包（证据完整性降级）。" >&2
  echo "[WARN] 建议先执行 sudo -v，或使用 --skip-tcpdump + 管理员镜像 pcap。" >&2
  echo "tcpdump unavailable (no root or no binary); skipped" > "$DIR/A_pcap_missing.txt"
fi

# ---- 环境元数据与起点 ----
{
  echo "date=$(date -Ins)"
  echo "host=$(hostname 2>/dev/null || echo unknown)"
  echo "user=$(id -un)"
  echo "arch=$(uname -m)"
  echo "kernel=$(uname -r)"
  echo "nproc=$(nproc 2>/dev/null || echo unknown)"
  echo "nvr_ip=$NVR_IP"
  echo "iface=$IFACE"
  echo "dec_log=$DEC_LOG"
  echo "app_log=$APP_LOG"
  echo "duration_s=$DURATION"
  echo "outdir=$DIR"
  echo "tcpdump_enabled=$TCPDUMP_OK"
  echo "skip_tcpdump=$SKIP_TCPDUMP"
  echo "has_nstat=$HAS_NSTAT"
  echo "has_top=$HAS_TOP"
  echo "has_ethtool=$HAS_ETHTOOL"
  echo "has_pkill=$HAS_PKILL"
  echo "can_root=$CAN_ROOT"
  echo "clock=$(date -Ins)"
} > "$DIR/A_env.txt"

{ date -Ins; wc -l "$DEC_LOG"; } > "$DIR/dec_start_lines.txt"

if [ "$HAS_ETHTOOL" -eq 1 ]; then
  { date -Ins; $SUDO ethtool -S "$IFACE" 2>&1 || true; } > "$DIR/A_ethtool_before.txt" 2>&1
else
  echo "ethtool not installed" > "$DIR/A_ethtool_before.txt"
fi

# ---- 事件模板 ----
TPL="$SCRIPT_DIR/../templates/stage_a_events.md"
if [ -r "$TPL" ]; then
  cp "$TPL" "$DIR/A_events.md"
else
  cat > "$DIR/A_events.md" <<'EOF'
# 阶段 A 事件记录（现场手工填写）
| 事件编号 | T_start – T_end | 影响路数 (x/47) | 是否多路同秒 | 同时段平台/运维动作 | 备注 |
|---|---|---|---|---|---|
| E-1 | | | | | |
EOF
fi

# ---- 启动/停止函数（Ctrl+C 或正常结束都封存产物）----
CAP_PID=""
SAMP_PID=""
FINALIZED=0

cleanup_finalize() {
  if [ "$FINALIZED" -eq 1 ]; then
    return 0
  fi
  FINALIZED=1
  trap - EXIT INT TERM

  echo "[INFO] 正在停止采集并封存产物..." >&2

  if [ -n "$SAMP_PID" ]; then
    kill "$SAMP_PID" 2>/dev/null || true
  fi

  if [ -n "$CAP_PID" ]; then
    if [ "$HAS_PKILL" -eq 1 ]; then
      $SUDO pkill -INT -f "tcpdump .*${DIR}/A_rtsp_" 2>/dev/null || true
    fi
    kill -INT "$CAP_PID" 2>/dev/null || true
    wait "$CAP_PID" 2>/dev/null || true
  fi

  if [ "$HAS_ETHTOOL" -eq 1 ]; then
    { date -Ins; $SUDO ethtool -S "$IFACE" 2>&1 || true; } > "$DIR/A_ethtool_after.txt" 2>&1
  else
    echo "ethtool not installed" > "$DIR/A_ethtool_after.txt"
  fi
  { date -Ins; wc -l "$DEC_LOG"; } > "$DIR/dec_end_lines.txt"

  {
    echo "end=$(date -Ins)"
    echo "outdir=$DIR"
    echo "pcap_files=$(ls "$DIR"/A_rtsp_*.pcap 2>/dev/null | wc -l | tr -d ' ')"
    start_lines=$(sed -n 's/^[[:space:]]*\([0-9][0-9]*\)[[:space:]]*.*/\1/p' "$DIR/dec_start_lines.txt" 2>/dev/null | tail -1)
    echo "dec_start_lines=${start_lines:-unknown}"
    echo "dec_end_lines=$(wc -l < "$DEC_LOG")"
    echo "events_filled=$(awk -F'|' '/^\|[[:space:]]*E-/{ if ($3 ~ /[^[:space:]]/) n++ } END { print n+0 }' "$DIR/A_events.md" 2>/dev/null)"
    echo "--- files ---"
    ls -lh "$DIR" 2>/dev/null
    echo "--- A_events.md ---"
    cat "$DIR/A_events.md" 2>/dev/null
  } > "$DIR/A_manifest.txt" 2>&1

  echo "[INFO] 阶段 A 采集结束，产物目录: $DIR" >&2
  echo "[INFO] 请核对 A_events.md 是否记录 >=2 次停顿，pcap 是否覆盖所有停顿秒。" >&2
  echo "[INFO] 产物清单: $DIR/A_manifest.txt" >&2
}

trap cleanup_finalize EXIT
trap 'echo "[INFO] 收到中断信号，提前封存..." >&2; cleanup_finalize; exit 0' INT TERM

# ---- 启动抓包 ----
if [ "$TCPDUMP_OK" -eq 1 ] && [ "$SKIP_TCPDUMP" -eq 0 ]; then
  REV=$(( (DURATION + 299) / 300 ))
  [ "$REV" -ge 2 ] || REV=2
  $SUDO timeout "$DURATION" tcpdump -i "$IFACE" -n -s 192 -G 300 -W "$REV" \
    -w "$DIR/A_rtsp_%Y%m%d_%H%M%S.pcap" \
    "host $NVR_IP and tcp port 554" > "$DIR/tcpdumpA.log" 2>&1 &
  CAP_PID=$!
  echo "$CAP_PID" > "$DIR/pcap_pid.txt"
fi

# ---- 启动网络栈采样 ----
nohup "$SAMPLER" "$NVR_IP" "$IFACE" "$DIR" >/dev/null 2>&1 &
SAMP_PID=$!
echo "$SAMP_PID" > "$DIR/sampler_pid.txt"

echo "[INFO] 开始采集: NVR=$NVR_IP IFACE=$IFACE duration=${DURATION}s" >&2
echo "[INFO] 产物目录: $DIR" >&2
echo "[INFO] 请同时观察业务日志并记录 $DIR/A_events.md；达到时长或 Ctrl+C 结束并自动封存。" >&2

END_TS=$(( $(date +%s) + DURATION ))
while [ "$(date +%s)" -lt "$END_TS" ]; do
  sleep 1
done

cleanup_finalize
