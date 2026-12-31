#!/bin/sh
# =============================================================
# sample_net.sh — 阶段 A 网络栈采样（每秒 ss/NIC/netdev，每 5 秒 nstat/top）
#
# 用法:
#   sample_net.sh <NVR_IP> <IFACE> <OUTDIR>
#
# 产物（追加写）:
#   A_ss.log      每秒 ss -tinH dst <NVR_IP>（队列/bytes_received/retrans/rto/cwnd）
#   A_nic.log     每秒 ip -s link show dev <IFACE>
#   A_netdev.log  每秒 /proc/net/dev
#   A_nstat.log   每 5 秒 nstat -az（TCP 重传/超时/丢重传等）
#   A_cpu.log     每 5 秒 top -b -n1 前 25 行
#
# 停止: 由调用方 kill 本进程 PID；不要直接对业务进程发信号。
# =============================================================
NVR_IP="$1"
IFACE="$2"
OUT="$3"
if [ -z "$NVR_IP" ] || [ -z "$IFACE" ] || [ -z "$OUT" ]; then
  echo "usage: $0 <NVR_IP> <IFACE> <OUTDIR>" >&2
  exit 2
fi

i=0
while :; do
  ts=$(date +%s%3N 2>/dev/null || date +%s000)
  { echo "### $ts"; ss -tinH dst "$NVR_IP" 2>&1; } >> "$OUT/A_ss.log"
  { echo "### $ts"; ip -s link show dev "$IFACE" 2>&1; } >> "$OUT/A_nic.log"
  { echo "### $ts"; cat /proc/net/dev 2>&1; } >> "$OUT/A_netdev.log"
  if [ $((i % 5)) -eq 0 ]; then
    { echo "### $ts"; nstat -az 2>/dev/null; } >> "$OUT/A_nstat.log"
    { echo "### $ts"; top -b -n1 2>/dev/null | head -25; } >> "$OUT/A_cpu.log"
  fi
  i=$((i + 1))
  sleep 1
done
