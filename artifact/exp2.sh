#!/usr/bin/env bash
set -euo pipefail

# Exp#2: collect overall P50/P95 using binaries built with TRACE_BOX_LATENCY=ON.
# Override TABLE, BUILD_DIR, OUT_DIR, METHODS, MEM_PROFILES, N_THREADS,
# REPEAT or MAX_TRACE_TIME_SEC through the environment. DRY_RUN=1 previews runs.
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TABLE="${TABLE:-$ROOT_DIR/scripts/missratiomem.csv}"
BUILD_DIR="${BUILD_DIR:-$ROOT_DIR/build_trace_lat/benchmarks}"
OUT_DIR="${OUT_DIR:-$ROOT_DIR/artifact/results/exp2}"
METHODS="${METHODS:-mlog,segcache,slab,LHD}"
MEM_PROFILES="${MEM_PROFILES:-wss,largemem,smallmem}"
N_THREADS="${N_THREADS:-1}"
REPEAT="${REPEAT:-5}"
MAX_TRACE_TIME_SEC="${MAX_TRACE_TIME_SEC:-0}"

source "$ROOT_DIR/artifact/scripts/trace_selection.sh"
artifact_parse_traces "3,7,26,34,45,50,meta" "$@"
source "$ROOT_DIR/artifact/scripts/plot_results.sh"
artifact_plot_check

REPLAY_TABLE="$(mktemp "${TMPDIR:-/tmp}/exp123_traces_XXXX.csv")"
trap 'rm -f "$REPLAY_TABLE"' EXIT
artifact_filter_traces "$TABLE" >"$REPLAY_TABLE"

bash "$ROOT_DIR/artifact/scripts/run_trace_replay_heap_table.sh" \
  --table "$REPLAY_TABLE" \
  --methods "$METHODS" \
  --build-dir "$BUILD_DIR" \
  --out-dir "$OUT_DIR" \
  --mem-profiles "$MEM_PROFILES" \
  --n-threads "$N_THREADS" \
  --repeat "$REPEAT" \
  --max-trace-time-sec "$MAX_TRACE_TIME_SEC"

# The shared runner allows these experiment-specific metrics to be empty.
if [[ "${DRY_RUN:-0}" != 1 ]]; then
  python3 - "$OUT_DIR/summary.csv" overall_lat_samples overall_p50_ns overall_p95_ns <<'CHECK_METRICS'
import csv
import sys

summary, *required = sys.argv[1:]
with open(summary, newline="") as stream:
    rows = list(csv.DictReader(stream))
if not rows:
    sys.exit(f"No experiment results in {summary}")
for row in rows:
    if row["status"] in ("skipped", "dry_run"):
        continue
    missing = [field for field in required if not row.get(field)]
    if missing:
        case = f"{row['method']}/{row['trace']}/{row['mem_profile']}/run{row['run']}"
        sys.exit(f"Missing required metrics {', '.join(missing)} for {case}. "
                 f"Check the replay binary's metric output. Results saved in {summary}")
CHECK_METRICS
fi

artifact_plot_run 2 "$OUT_DIR" "$TRACES_CSV" "$REPEAT"
