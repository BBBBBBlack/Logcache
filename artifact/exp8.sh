#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TABLE="${TABLE:-$ROOT_DIR/scripts/missratiomem.csv}"
BUILD_ROOT="${BUILD_ROOT:-$ROOT_DIR/artifact/build/exp8}"
BUILD_DIR="${BUILD_DIR:-$BUILD_ROOT/benchmarks}"
CONF_SOURCE_DIR="${CONF_SOURCE_DIR:-$ROOT_DIR/build_o3/benchmarks}"
OUT_DIR="${OUT_DIR:-$ROOT_DIR/artifact/results/exp8}"
METHODS="${METHODS:-mlog}"
TRACES_CSV="${TRACES_CSV:-50,meta}"
K_LIST="${K_LIST:-1,2,4,8,12,16}"
REPEAT="${REPEAT:-3}"
BUILD_JOBS="${BUILD_JOBS:-8}"
MAX_TRACE_TIME_SEC="${MAX_TRACE_TIME_SEC:-0}"
MEM_PROFILES="${MEM_PROFILES:-largemem,smallmem}"
SKIP_CASES="${SKIP_CASES:-}"
DRY_RUN="${DRY_RUN:-0}"
DISABLE_GROW="${DISABLE_GROW:-1}"
DISABLE_ROTATE="${DISABLE_ROTATE:-1}"
AGGREGATE_ONLY="${AGGREGATE_ONLY:-0}"

usage() {
  cat <<'EOF'
Usage:
  artifact/exp8.sh [options]

Options:
  --table FILE               Trace heap table. Default: scripts/missratiomem.csv
  --build-root DIR           CMake build root. Default: artifact/build/exp8
  --build-dir DIR            Benchmarks dir containing trace_replay_mlog. Default: <build-root>/benchmarks
  --out-dir DIR              Output directory. Default: artifact/results/exp8
  --traces LIST              Comma-separated traces to run. Default: 50,meta
  --k-list LIST              Comma-separated fixed k values. Default: 1,2,4,8,12,16
  --repeat N                 Repeat count per point. Default: 3
  --build-jobs N             Parallel build jobs. Default: 8
  --max-trace-time-sec N     Forwarded to trace replay runner. Default: 0
  --mem-profiles LIST        Comma-separated mem profiles. Default: largemem,smallmem
  --skip-cases LIST          Forwarded skip cases. Format: method:trace:profile,...
  --disable-grow 0|1         Disable EHR grow during experiment. Default: 3
  --disable-rotate 0|1       Disable EHR rotate during experiment. Default: 3
  --aggregate-only           Rebuild summary_k_sweep.csv from existing k*/summary.csv
  --dry-run                  Print planned runs without executing.
  -h, --help                 Show this help.

Outputs:
  <out-dir>/summary_k_sweep.csv
  <out-dir>/k*/summary.csv
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --table)
      [[ $# -ge 2 ]] || { echo "missing value for --table" >&2; exit 1; }
      TABLE="$2"
      shift 2
      ;;
    --build-root)
      [[ $# -ge 2 ]] || { echo "missing value for --build-root" >&2; exit 1; }
      BUILD_ROOT="$2"
      shift 2
      ;;
    --build-dir)
      [[ $# -ge 2 ]] || { echo "missing value for --build-dir" >&2; exit 1; }
      BUILD_DIR="$2"
      shift 2
      ;;
    --out-dir)
      [[ $# -ge 2 ]] || { echo "missing value for --out-dir" >&2; exit 1; }
      OUT_DIR="$2"
      shift 2
      ;;
    --traces|--trace)
      [[ $# -ge 2 ]] || { echo "missing value for --traces" >&2; exit 1; }
      TRACES_CSV="$2"
      shift 2
      ;;
    --k-list)
      [[ $# -ge 2 ]] || { echo "missing value for --k-list" >&2; exit 1; }
      K_LIST="$2"
      shift 2
      ;;
    --repeat)
      [[ $# -ge 2 ]] || { echo "missing value for --repeat" >&2; exit 1; }
      REPEAT="$2"
      shift 2
      ;;
    --build-jobs)
      [[ $# -ge 2 ]] || { echo "missing value for --build-jobs" >&2; exit 1; }
      BUILD_JOBS="$2"
      shift 2
      ;;
    --max-trace-time-sec)
      [[ $# -ge 2 ]] || { echo "missing value for --max-trace-time-sec" >&2; exit 1; }
      MAX_TRACE_TIME_SEC="$2"
      shift 2
      ;;
    --mem-profiles)
      [[ $# -ge 2 ]] || { echo "missing value for --mem-profiles" >&2; exit 1; }
      MEM_PROFILES="$2"
      shift 2
      ;;
    --skip-cases)
      [[ $# -ge 2 ]] || { echo "missing value for --skip-cases" >&2; exit 1; }
      SKIP_CASES="$2"
      shift 2
      ;;
    --disable-grow)
      [[ $# -ge 2 ]] || { echo "missing value for --disable-grow" >&2; exit 1; }
      DISABLE_GROW="$2"
      shift 2
      ;;
    --disable-rotate)
      [[ $# -ge 2 ]] || { echo "missing value for --disable-rotate" >&2; exit 1; }
      DISABLE_ROTATE="$2"
      shift 2
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    --aggregate-only)
      AGGREGATE_ONLY=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "unknown option: $1" >&2
      usage >&2
      exit 1
      ;;
  esac
done

if [[ ! -f "$TABLE" ]]; then
  echo "[ERROR] table file not found: $TABLE" >&2
  exit 1
fi
if [[ ! "$REPEAT" =~ ^[0-9]+$ || "$REPEAT" -lt 1 ]]; then
  echo "[ERROR] --repeat must be a positive integer" >&2
  exit 1
fi
if [[ ! "$BUILD_JOBS" =~ ^[0-9]+$ || "$BUILD_JOBS" -lt 1 ]]; then
  echo "[ERROR] --build-jobs must be a positive integer" >&2
  exit 1
fi
if [[ ! "$MAX_TRACE_TIME_SEC" =~ ^[0-9]+$ ]]; then
  echo "[ERROR] --max-trace-time-sec must be an unsigned integer" >&2
  exit 1
fi
if [[ ! "$DISABLE_GROW" =~ ^[01]$ ]]; then
  echo "[ERROR] --disable-grow must be 0 or 1" >&2
  exit 1
fi
if [[ ! "$DISABLE_ROTATE" =~ ^[01]$ ]]; then
  echo "[ERROR] --disable-rotate must be 0 or 1" >&2
  exit 1
fi
if [[ ! "$AGGREGATE_ONLY" =~ ^[01]$ ]]; then
  echo "[ERROR] --aggregate-only must be 0 or 1" >&2
  exit 1
fi

source "$ROOT_DIR/artifact/scripts/trace_selection.sh"
source "$ROOT_DIR/artifact/scripts/plot_results.sh"
artifact_plot_check
REPLAY_TABLE="$(mktemp "${TMPDIR:-/tmp}/exp8_traces_XXXX.csv")"
trap 'rm -f "$REPLAY_TABLE"' EXIT
artifact_filter_traces "$TABLE" >"$REPLAY_TABLE"
TABLE="$REPLAY_TABLE"

IFS=',' read -r -a K_VALUES_RAW <<<"$K_LIST"
K_VALUES=()
declare -A K_SEEN=()
for token in "${K_VALUES_RAW[@]}"; do
  k="$(printf '%s' "$token" | tr -d '[:space:]\r')"
  if [[ -z "$k" ]]; then
    continue
  fi
  if [[ ! "$k" =~ ^[0-9]+$ || "$k" -lt 1 || "$k" -gt 16 ]]; then
    echo "[ERROR] invalid k value: '$token' (allowed: 1..16)" >&2
    exit 1
  fi
  if [[ -n "${K_SEEN[$k]:-}" ]]; then
    continue
  fi
  K_SEEN[$k]=1
  K_VALUES+=("$k")
done
if [[ ${#K_VALUES[@]} -eq 0 ]]; then
  echo "[ERROR] k-list is empty after parsing" >&2
  exit 1
fi

mkdir -p "$OUT_DIR"
SUMMARY_FILE="$OUT_DIR/summary_k_sweep.csv"
echo "k,disable_grow,disable_rotate,trace,mem_profile,sweep,run,n_thread,mlog_number,heap_mem,status,runner_rc,point_has_failures,runtime_s,throughput_mqps,avg_latency_ns,miss_ratio,n_req,n_miss,throughput_wo_miss_mqps,gc_runs,gc_moved_items,gc_deleted_items,gc_moved_bytes,gc_reclaimed_bytes,live_bytes_moved_per_reclaimed_byte,gc_efficiency,log_file,point_summary_file" >"$SUMMARY_FILE"
overall_rc=0

extract_gc_metrics() {
  local log_file="$1"
  awk '
  match($0, /mlog gc summary: runs=([0-9]+) moved_items=([0-9]+) deleted_items=([0-9]+) moved_bytes=([0-9]+) reclaimed_bytes=([0-9]+) live_bytes_moved_per_reclaimed_byte=([0-9.]+) gc_efficiency=([0-9.]+)/, m) {
    runs = m[1];
    moved_items = m[2];
    deleted_items = m[3];
    moved_bytes = m[4];
    reclaimed_bytes = m[5];
    lbmr = m[6];
    gc_eff = m[7];
  }
  END {
    printf "%s,%s,%s,%s,%s,%s,%s\n",
           runs, moved_items, deleted_items, moved_bytes, reclaimed_bytes,
           lbmr, gc_eff;
  }' "$log_file"
}

resolve_log_path() {
  local raw_path="$1"
  if [[ -f "$raw_path" ]]; then
    printf '%s\n' "$raw_path"
    return 0
  fi
  if [[ -f "$ROOT_DIR/$raw_path" ]]; then
    printf '%s\n' "$ROOT_DIR/$raw_path"
    return 0
  fi
  printf '%s\n' "$raw_path"
}

append_point_summary_rows() {
  local k="$1"
  local point_summary="$2"
  local runner_rc="$3"
  local point_has_failures

  point_has_failures="$(
    awk -F',' '
      NR == 1 { next }
      $9 != "ok" && $9 != "dry_run" && $9 != "skipped" { found = 1 }
      END { print found ? 1 : 0 }
    ' "$point_summary"
  )"
  if [[ $runner_rc -ne 0 ]]; then
    point_has_failures=1
  fi

  while IFS=',' read -r method trace mem_profile sweep run n_thread mlog_number heap_mem status runtime_s throughput_mqps avg_latency_ns miss_ratio n_req n_miss throughput_wo_miss_mqps overall_lat_samples overall_p50_ns overall_p95_ns overall_p99_ns overall_max_ns log_file; do
    if [[ "$method" == "method" ]]; then
      continue
    fi

    gc_runs=""
    gc_moved_items=""
    gc_deleted_items=""
    gc_moved_bytes=""
    gc_reclaimed_bytes=""
    lbmr=""
    gc_eff=""

    if [[ "$DRY_RUN" != "1" && "$status" == ok* && -n "$log_file" ]]; then
      resolved_log_file="$(resolve_log_path "$log_file")"
      if [[ -f "$resolved_log_file" ]]; then
        gc_metrics="$(extract_gc_metrics "$resolved_log_file")"
        IFS=',' read -r gc_runs gc_moved_items gc_deleted_items gc_moved_bytes gc_reclaimed_bytes lbmr gc_eff <<<"$gc_metrics"
      fi
    fi

    echo "${k},${DISABLE_GROW},${DISABLE_ROTATE},${trace},${mem_profile},${sweep},${run},${n_thread},${mlog_number},${heap_mem},${status},${runner_rc},${point_has_failures},${runtime_s},${throughput_mqps},${avg_latency_ns},${miss_ratio},${n_req},${n_miss},${throughput_wo_miss_mqps},${gc_runs},${gc_moved_items},${gc_deleted_items},${gc_moved_bytes},${gc_reclaimed_bytes},${lbmr},${gc_eff},${log_file},${point_summary}" >>"$SUMMARY_FILE"
  done <"$point_summary"
}

cd "$ROOT_DIR"

if [[ "$DRY_RUN" != "1" && "$AGGREGATE_ONLY" != "1" ]]; then
  if [[ ! -f "$BUILD_ROOT/CMakeCache.txt" ]]; then
    cmake -S "$ROOT_DIR" -B "$BUILD_ROOT"
  fi
  cmake --build "$BUILD_ROOT" --target trace_replay_mlog -j "$BUILD_JOBS"
  if [[ ! -f "$BUILD_DIR/trace_replay_mlog.conf" ]]; then
    cp "$CONF_SOURCE_DIR/trace_replay_mlog.conf" "$BUILD_DIR/trace_replay_mlog.conf"
  fi
fi

echo "table: $TABLE"
echo "build root: $BUILD_ROOT"
echo "build dir: $BUILD_DIR"
echo "out dir: $OUT_DIR"
echo "traces: $TRACES_CSV"
echo "k sweep: ${K_VALUES[*]}"
echo "repeat: $REPEAT"
echo "mem profiles: $MEM_PROFILES"
echo "disable grow: $DISABLE_GROW"
echo "disable rotate: $DISABLE_ROTATE"
echo "aggregate only: $AGGREGATE_ONLY"
echo "dry run: $DRY_RUN"
echo

if [[ "$AGGREGATE_ONLY" == "1" ]]; then
  found_existing=0
  for point_dir in "$OUT_DIR"/k*; do
    if [[ ! -d "$point_dir" ]]; then
      continue
    fi
    k_name="${point_dir##*/}"
    k="${k_name#k}"
    if [[ ! "$k" =~ ^[0-9]+$ ]]; then
      continue
    fi
    point_summary="$point_dir/summary.csv"
    if [[ ! -f "$point_summary" ]]; then
      continue
    fi
    found_existing=1
    append_point_summary_rows "$k" "$point_summary" 0
  done
  if [[ "$found_existing" == "0" ]]; then
    echo "[ERROR] no existing k*/summary.csv found under $OUT_DIR" >&2
    exit 1
  fi
  echo
  echo "summary: $SUMMARY_FILE"
  artifact_plot_run 8 "$OUT_DIR" "$TRACES_CSV" "$REPEAT"
  exit 0
fi

for k in "${K_VALUES[@]}"; do
  point_out_dir="$OUT_DIR/k${k}"
  mkdir -p "$point_out_dir"

  echo "[K=$k] running trace replay sweep"
  point_table="$TABLE"
  runner_cmd=(
    bash "$ROOT_DIR/artifact/scripts/run_trace_replay_heap_table.sh"
    --table "$point_table"
    --methods "$METHODS"
    --build-dir "$BUILD_DIR"
    --out-dir "$point_out_dir"
    --repeat "$REPEAT"
    --max-trace-time-sec "$MAX_TRACE_TIME_SEC"
    --mem-profiles "$MEM_PROFILES"
  )
  if [[ -n "$SKIP_CASES" ]]; then
    runner_cmd+=(--skip-cases "$SKIP_CASES")
  fi
  set +e
  env \
    SEGCACHE_EHR_FIXED_K="$k" \
    SEGCACHE_EHR_DISABLE_GROW="$DISABLE_GROW" \
    SEGCACHE_EHR_DISABLE_ROTATE="$DISABLE_ROTATE" \
    DRY_RUN="$DRY_RUN" \
    "${runner_cmd[@]}"
  runner_rc=$?
  set -e

  point_summary="$point_out_dir/summary.csv"
  if [[ ! -f "$point_summary" ]]; then
    if [[ "$DRY_RUN" == "1" ]]; then
      continue
    fi
    if [[ $runner_rc -ne 0 ]]; then
      echo "[ERROR] trace replay runner failed for k=$k and did not produce summary: $point_summary" >&2
    fi
    echo "[ERROR] missing point summary: $point_summary" >&2
    exit 1
  fi

  append_point_summary_rows "$k" "$point_summary" "$runner_rc"
  if [[ $runner_rc -ne 0 ]]; then
    overall_rc=1
    echo "[WARN] trace replay runner returned non-zero for k=$k; aggregated rows from $point_summary anyway" >&2
  fi
done

echo
echo "summary: $SUMMARY_FILE"
if [[ "$overall_rc" == 0 ]]; then
  artifact_plot_run 8 "$OUT_DIR" "$TRACES_CSV" "$REPEAT"
fi
exit $overall_rc
