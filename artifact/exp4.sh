#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TABLE="${TABLE:-$ROOT_DIR/scripts/missratiomem.csv}"
BUILD_ROOT="${BUILD_ROOT:-$ROOT_DIR/artifact/build/exp4}"
BUILD_DIR="${BUILD_DIR:-$BUILD_ROOT/benchmarks}"
CONF_SOURCE_DIR="${CONF_SOURCE_DIR:-$ROOT_DIR/build_o3/benchmarks}"
OUT_DIR="${OUT_DIR:-$ROOT_DIR/artifact/results/exp4}"
LAT_CSV_DIR="${LAT_CSV_DIR:-$OUT_DIR/latency_csv}"
METHODS="${METHODS:-segcache,mlog,slab,LHD}"
REPEAT="${REPEAT:-1}"
BUILD_JOBS="${BUILD_JOBS:-8}"
TRACE_BOX_LATENCY_SAMPLE_SHIFT="${TRACE_BOX_LATENCY_SAMPLE_SHIFT:-10}"
MAX_TRACE_TIME_SEC="${MAX_TRACE_TIME_SEC:-0}"

source "$ROOT_DIR/artifact/scripts/trace_selection.sh"
artifact_parse_traces "3,7,26,34,45,50,meta" "$@"
source "$ROOT_DIR/artifact/scripts/plot_results.sh"
artifact_plot_check
REPLAY_TABLE="$(mktemp "${TMPDIR:-/tmp}/exp4_traces_XXXX.csv")"
trap 'rm -f "$REPLAY_TABLE"' EXIT
artifact_filter_traces "$TABLE" >"$REPLAY_TABLE"

mkdir -p "$OUT_DIR" "$LAT_CSV_DIR" "$OUT_DIR/runtime"

cd "$ROOT_DIR"

cmake -S "$ROOT_DIR" -B "$BUILD_ROOT" \
  -DTRACE_BOX_LATENCY=ON \
  -DTRACE_BOX_LATENCY_SAMPLE_SHIFT="$TRACE_BOX_LATENCY_SAMPLE_SHIFT"

cmake --build "$BUILD_ROOT" \
  --target trace_replay_mlog trace_replay_seg trace_replay_slab trace_replay_LHD \
  -j "$BUILD_JOBS"

for conf_name in \
  trace_replay_seg.conf \
  trace_replay_mlog.conf \
  trace_replay_slab.conf \
  trace_replay_LHD.conf; do
  if [[ ! -f "$BUILD_DIR/$conf_name" ]]; then
    if [[ ! -f "$CONF_SOURCE_DIR/$conf_name" ]]; then
      echo "missing conf source: $CONF_SOURCE_DIR/$conf_name" >&2
      exit 1
    fi
    cp "$CONF_SOURCE_DIR/$conf_name" "$BUILD_DIR/$conf_name"
  fi
done

find "$OUT_DIR/runtime" -maxdepth 1 -type f -name 'trace_replay_*.lat.pid*.csv' -delete
find "$LAT_CSV_DIR" -maxdepth 1 -type f -name '*.csv' -delete

CAPTURE_LATENCY_MANIFEST=1 artifact/scripts/run_trace_replay_heap_table.sh \
  --table "$REPLAY_TABLE" \
  --methods "$METHODS" \
  --build-dir "$BUILD_DIR" \
  --out-dir "$OUT_DIR" \
  --max-trace-time-sec "$MAX_TRACE_TIME_SEC" \
  --repeat "$REPEAT"

find "$OUT_DIR/runtime" -maxdepth 1 -type f -name 'trace_replay_*.lat.pid*.csv' \
  -exec mv {} "$LAT_CSV_DIR"/ \;

echo "summary: $OUT_DIR/summary.csv"
echo "latency csv dir: $LAT_CSV_DIR"

artifact_plot_run 4 "$OUT_DIR" "$TRACES_CSV" "$REPEAT" "$LAT_CSV_DIR"
