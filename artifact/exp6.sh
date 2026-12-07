#!/usr/bin/bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"
TABLE="${TABLE:-$ROOT_DIR/scripts/missratiomem.csv}"
OUT_DIR="${OUT_DIR:-$ROOT_DIR/artifact/results/exp6}"
REPEAT="${REPEAT:-3}"

source "$ROOT_DIR/artifact/scripts/trace_selection.sh"
artifact_parse_traces "3,26,45,50" "$@"
source "$ROOT_DIR/artifact/scripts/plot_results.sh"
artifact_plot_check
REPLAY_TABLE="$(mktemp "${TMPDIR:-/tmp}/exp6_traces_XXXX.csv")"
trap 'rm -f "$REPLAY_TABLE"' EXIT
artifact_filter_traces "$TABLE" >"$REPLAY_TABLE"

artifact/scripts/run_trace_replay_heap_table.sh \
    --table "$REPLAY_TABLE" \
    --methods mlog \
    --build-dir "${BUILD_DIR:-$ROOT_DIR/build_o3/benchmarks}" \
    --out-dir "$OUT_DIR" \
    --repeat "$REPEAT"


artifact_plot_run 6 "$OUT_DIR" "$TRACES_CSV" "$REPEAT"
