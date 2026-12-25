#!/usr/bin/env bash
set -euo pipefail

# Nofar deployment launcher with decoder diagnostics enabled.
# Override NOFAR_BIN/LOG_DIR when the deployment layout differs.
LOG_DIR="${LOG_DIR:-/data/seu/out/logs}"
DEC_LOG_FILE="${DEC_LOG_FILE:-${LOG_DIR}/dec.jsonl}"
APP_LOG_FILE="${APP_LOG_FILE:-${LOG_DIR}/log_all}"

mkdir -p "$(dirname "$DEC_LOG_FILE")" "$(dirname "$APP_LOG_FILE")"

touch "$DEC_LOG_FILE" "$APP_LOG_FILE"

if [[ -n "${NOFAR_BIN:-}" ]]; then
    BIN="$NOFAR_BIN"
else
    BIN="$(ls -t ./dist/nofar-ai-box*.bin 2>/dev/null | head -n 1 || true)"
fi

if [[ -z "$BIN" || ! -f "$BIN" ]]; then
    echo "未找到打包产物（dist/nofar-ai-box*.bin），请先执行: python3 -m PyInstaller main.spec --clean" >&2
    exit 1
fi

# Use an absolute path so exec does not depend on PATH resolution.
BIN="$(readlink -f "$BIN")"
if [[ ! -x "$BIN" ]]; then
    echo "打包产物不可执行（缺 x 权限）: $BIN" >&2
    exit 1
fi

# The decoder implementation reads ASCEND_DEC_LOG*, not SOPHON_DEC_LOG*.
export ASCEND_DEC_LOG="${ASCEND_DEC_LOG:-frames}"
export ASCEND_DEC_LOG_SAMPLE="${ASCEND_DEC_LOG_SAMPLE:-10}"
export ASCEND_DEC_LOG_SLOW_MS="${ASCEND_DEC_LOG_SLOW_MS:-200}"
export ASCEND_DEC_LOG_FILE="$DEC_LOG_FILE"
export PY_VIDEODEC_SKIP_B="${PY_VIDEODEC_SKIP_B:-1}"

printf '启动: %s\n' "$BIN"
printf '解码诊断: ASCEND_DEC_LOG=%s, file=%s\n' "$ASCEND_DEC_LOG" "$ASCEND_DEC_LOG_FILE"
nohup "$BIN" >"$APP_LOG_FILE" 2>&1 &
printf 'PID: %s\n' "$!"
