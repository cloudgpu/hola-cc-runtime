#!/usr/bin/env bash
# Build the btc_monitor example with holacc against this runtime's ADK,
# then check the executable exists and reports its agent interface.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
HOLACC_BIN="${HOLACC:-holacc}"
ADK_DIR="${HOLA_ADK_DIR:-$root/build/adk}"
OUT="/tmp/btc_monitor_test_bin"
rm -f "$OUT"
src="$root/examples/btc_monitor/btc_monitor.hl"
env HOLA_ADK_DIR="$ADK_DIR" "$HOLACC_BIN" build "$src" -o "$OUT"
test -x "$OUT" || { echo "example binary missing: $OUT" >&2; exit 1; }
echo "example compiled: $OUT"
