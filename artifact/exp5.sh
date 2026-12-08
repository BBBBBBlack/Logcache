#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_ROOT="${BUILD_ROOT:-$ROOT/artifact/build/exp5}"
OUT_DIR="${OUT_DIR:-$ROOT/artifact/results/exp5}"
TABLE="${TABLE:-$ROOT/scripts/missratiomem.csv}"
BASE_CONF="${BASE_CONF:-$ROOT/build_o3/benchmarks/trace_replay_mlog.conf}"
TRACE_DIR="${TRACE_DIR:-/mnt/data/segbin}"
VARIANTS="${VARIANTS:-full,key_hash,simple_expiry,chain_hash}"
MEM_PROFILES="${MEM_PROFILES:-largemem}"
MAX_TRACE_TIME_SEC="${MAX_TRACE_TIME_SEC:-0}"
N_THREADS="${N_THREADS:-}"
MLOG_NUMBERS="${MLOG_NUMBERS:-}"
REPEAT="${REPEAT:-1}"
FORCE_EXPIRY_INDEX="${FORCE_EXPIRY_INDEX:-ON}"
DRY_RUN="${DRY_RUN:-0}"
RESUME="${RESUME:-0}"
DEFER_TRACES="${DEFER_TRACES:-}"

# Keep TRACE_DIR as the environment fallback; --trace-dir matches Exp#9.
trace_args=()
while (($#)); do
    case "$1" in
        --trace-dir)
            if [[ $# -lt 2 || -z "$2" || "$2" == --* ]]; then
                echo "--trace-dir requires a directory" >&2
                exit 2
            fi
            TRACE_DIR="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: bash artifact/exp5.sh [--traces LIST] [--repeat N] [--trace-dir DIR]"
            echo "Default paper traces: 3,7,26,34,45,50,meta"
            exit 0
            ;;
        *)
            trace_args+=("$1")
            shift
            ;;
    esac
done
source "$ROOT/artifact/scripts/trace_selection.sh"
artifact_parse_traces "3,7,26,34,45,50,meta" "${trace_args[@]}"
source "$ROOT/artifact/scripts/plot_results.sh"
artifact_plot_check
REPLAY_TABLE="$(mktemp "${TMPDIR:-/tmp}/exp5_traces_XXXX.csv")"
trap 'rm -f "$REPLAY_TABLE"' EXIT
artifact_filter_traces "$TABLE" >"$REPLAY_TABLE"
TABLE="$REPLAY_TABLE"

if [[ ! -f "$TABLE" || ! -f "$BASE_CONF" ]]; then
    echo "missing TABLE or BASE_CONF: $TABLE $BASE_CONF" >&2
    exit 1
fi
case "$FORCE_EXPIRY_INDEX" in ON|OFF) ;; *) echo "FORCE_EXPIRY_INDEX must be ON or OFF" >&2; exit 1 ;; esac
case "$DRY_RUN" in 0|1) ;; *) echo "DRY_RUN must be 0 or 1" >&2; exit 1 ;; esac
case "$RESUME" in 0|1) ;; *) echo "RESUME must be 0 or 1" >&2; exit 1 ;; esac
if [[ -n "$N_THREADS" && -n "$MLOG_NUMBERS" ]]; then
    echo "set only one of N_THREADS and MLOG_NUMBERS (the replay runner treats them as separate sweeps)" >&2
    exit 1
fi

IFS=',' read -r -a selected <<<"$VARIANTS"
if [[ ${#selected[@]} -eq 0 ]]; then
    echo "VARIANTS must not be empty" >&2
    exit 1
fi
for variant in "${selected[@]}"; do
    case "$variant" in
        full|key_hash|simple_expiry|chain_hash) ;;
        no_holes|no_lru|no_holes_no_lru)
            echo "$variant is not available: current mlog has no hole allocator or object-level LRU" >&2
            exit 1
            ;;
        *) echo "unknown variant: $variant" >&2; exit 1 ;;
    esac
done

mkdir -p "$OUT_DIR"
for variant in "${selected[@]}"; do
    build="$BUILD_ROOT/$variant"
    cmake -S "$ROOT" -B "$build" -DCMAKE_BUILD_TYPE=Release \
        -DMLOG_ABLATION="$variant" \
        -DMLOG_ABLATION_FORCE_EXPIRY_INDEX="$FORCE_EXPIRY_INDEX"
    cmake --build "$build" --target trace_replay_mlog -j "${JOBS:-4}"
    mkdir -p "$build/benchmarks"
    cp "$BASE_CONF" "$build/benchmarks/trace_replay_mlog.conf"
done

case_ablation() {
    case "$1" in
        full) echo none ;;
        key_hash) echo EHR_to_key_hash ;;
        simple_expiry) echo FINEdex_to_ordered_map ;;
        chain_hash) echo cuckoo_to_chained_buckets ;;
    esac
}

row_table="$(mktemp "${TMPDIR:-/tmp}/mlog_ablation_trace_XXXX.csv")"
trap 'rm -f "$row_table" "$REPLAY_TABLE"' EXIT
mapfile -t trace_rows < <(awk -F '[,\t ]+' '
    NR > 1 && $0 !~ /^[[:space:]]*(#|$)/ { print NR "\t" $1 }
' "$TABLE")
if [[ ${#trace_rows[@]} -eq 0 ]]; then
    echo "no traces in $TABLE" >&2
    exit 1
fi
if [[ -n "$DEFER_TRACES" ]]; then
    ordered_rows=()
    deferred_rows=()
    for trace_row in "${trace_rows[@]}"; do
        IFS=$'\t' read -r _ trace_raw <<<"$trace_row"
        trace="${trace_raw,,}"
        trace="${trace#cluster}"
        if [[ ",$DEFER_TRACES," == *",$trace,"* ]]; then
            deferred_rows+=("$trace_row")
        else
            ordered_rows+=("$trace_row")
        fi
    done
    trace_rows=("${ordered_rows[@]}" "${deferred_rows[@]}")
fi

summary="$OUT_DIR/summary.csv"
if [[ "$RESUME" == 1 ]]; then
    IFS=',' read -r -a profiles <<<"$MEM_PROFILES"

    rebuild_summaries() (
        summary_tmp="$(mktemp "$OUT_DIR/.summary.XXXXXX")"
        trap 'rm -f "$summary_tmp" "${trace_tmp:-}"' EXIT
        for row in "${trace_rows[@]}"; do
            IFS=$'\t' read -r _ trace_raw <<<"$row"
            trace="${trace_raw,,}"
            trace="${trace#cluster}"
            trace_summary="$OUT_DIR/trace_$trace/summary.csv"
            mkdir -p "$(dirname "$trace_summary")"
            trace_tmp="$(mktemp "$OUT_DIR/trace_$trace/.summary.XXXXXX")"
            for variant in "${selected[@]}"; do
                case_summary="$OUT_DIR/trace_$trace/$variant/summary.csv"
                [[ -s "$case_summary" ]] || continue
                header="$(head -n 1 "$case_summary")"
                if [[ ! -s "$summary_tmp" ]]; then
                    printf 'variant,ablation,%s\n' "$header" >"$summary_tmp"
                fi
                if [[ ! -s "$trace_tmp" ]]; then
                    printf 'variant,ablation,%s\n' "$header" >"$trace_tmp"
                fi
                ablation="$(case_ablation "$variant")"
                awk -F, -v variant="$variant" -v ablation="$ablation" -v profiles="$MEM_PROFILES" \
                    'NR > 1 && index("," profiles ",", "," $3 ",") { print variant "," ablation "," $0 }' "$case_summary" \
                    >>"$trace_tmp"
                awk -F, -v variant="$variant" -v ablation="$ablation" -v profiles="$MEM_PROFILES" \
                    'NR > 1 && index("," profiles ",", "," $3 ",") { print variant "," ablation "," $0 }' "$case_summary" \
                    >>"$summary_tmp"
            done
            mv "$trace_tmp" "$trace_summary"
            trace_tmp=""
        done
        mv "$summary_tmp" "$summary"
        summary_tmp=""
    )

    failures=0
    rebuild_summaries
    for trace_row in "${trace_rows[@]}"; do
        IFS=$'\t' read -r row_num trace_raw <<<"$trace_row"
        trace="${trace_raw,,}"
        trace="${trace#cluster}"
        awk -v row="$row_num" 'NR == 1 || NR == row { print }' "$TABLE" >"$row_table"
        trace_out="$OUT_DIR/trace_$trace"
        mkdir -p "$trace_out"
        for variant in "${selected[@]}"; do
            case_summary="$trace_out/$variant/summary.csv"
            for profile in "${profiles[@]}"; do
                if [[ -f "$case_summary" && -z "$N_THREADS" && -z "$MLOG_NUMBERS" ]] &&
                    python3 - "$case_summary" "$profile" "$REPEAT" <<'CHECK_REPEAT'
import csv
import sys
with open(sys.argv[1], newline="") as stream:
    rows = [r for r in csv.DictReader(stream) if r["mem_profile"] == sys.argv[2]]
repeat = int(sys.argv[3])
complete = (len(rows) == repeat and all(r["status"] == "ok" for r in rows)
            and {int(r["run"]) for r in rows} == set(range(1, repeat + 1)))
sys.exit(0 if complete else 1)
CHECK_REPEAT
                then
                    echo "[SKIP] trace=$trace variant=$variant profile=$profile already ok"
                    continue
                fi

                echo "[RUN ] trace=$trace variant=$variant profile=$profile"
                run_out="$trace_out/${variant}_resume_$profile"
                args=(--table "$row_table" --methods mlog
                  --build-dir "$BUILD_ROOT/$variant/benchmarks"
                  --out-dir "$run_out" --mem-profiles "$profile"
                  --max-trace-time-sec "$MAX_TRACE_TIME_SEC" --repeat "$REPEAT")
                if [[ -n "$N_THREADS" ]]; then args+=(--n-threads "$N_THREADS"); fi
                if [[ -n "$MLOG_NUMBERS" ]]; then args+=(--mlog-numbers "$MLOG_NUMBERS"); fi
                if [[ "$DRY_RUN" == 1 ]]; then args+=(--dry-run); fi
                if ! TRACE_PATH_FROM=/data/segcache_bin TRACE_PATH_TO="$TRACE_DIR" \
                    "$ROOT/artifact/scripts/run_trace_replay_heap_table.sh" "${args[@]}"; then
                    failures=$((failures + 1))
                fi
                if [[ -s "$run_out/summary.csv" ]]; then
                    mkdir -p "$(dirname "$case_summary")"
                    python3 - "$case_summary" "$run_out/summary.csv" "$profile" <<'REPLACE_PROFILE'
import csv
import os
from pathlib import Path
import sys
import tempfile
path, fresh, profile = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
with fresh.open(newline="") as stream:
    reader = csv.DictReader(stream)
    fields, new = reader.fieldnames, list(reader)
old = []
if path.exists():
    with path.open(newline="") as stream:
        old = [r for r in csv.DictReader(stream) if r["mem_profile"] != profile]
with tempfile.NamedTemporaryFile(mode="w", newline="", dir=path.parent, delete=False) as stream:
    temporary = Path(stream.name)
    writer = csv.DictWriter(stream, fieldnames=fields)
    writer.writeheader()
    writer.writerows(old + new)
try:
    os.replace(temporary, path)
finally:
    temporary.unlink(missing_ok=True)
REPLACE_PROFILE
                else
                    failures=$((failures + 1))
                fi
                rebuild_summaries
            done
        done
        echo "trace $trace summary: $trace_out/summary.csv"
    done
    rebuild_summaries
    echo "combined summary: $summary"
    if [[ "$failures" -gt 0 ]]; then
        echo "failed replay groups: $failures" >&2
        exit 1
    fi
    artifact_plot_run 5 "$OUT_DIR" "$TRACES_CSV" "$REPEAT"
    exit 0
fi

: >"$summary"
failures=0
for trace_row in "${trace_rows[@]}"; do
    IFS=$'\t' read -r row_num trace_raw <<<"$trace_row"
    trace="${trace_raw,,}"
    trace="${trace#cluster}"
    if [[ ! "$trace" =~ ^[0-9]+$ && "$trace" != meta ]]; then
        echo "invalid trace in $TABLE: $trace_raw" >&2
        exit 1
    fi
    awk -v row="$row_num" 'NR == 1 || NR == row { print }' "$TABLE" >"$row_table"
    trace_out="$OUT_DIR/trace_$trace"
    mkdir -p "$trace_out"

    trace_summary="$trace_out/summary.csv"
    : >"$trace_summary"
    for variant in "${selected[@]}"; do
        build="$BUILD_ROOT/$variant"
        ablation="$(case_ablation "$variant")"
        echo "[ABLATION] trace=$trace variant=$variant change=$ablation"
        args=(--table "$row_table" --methods mlog --build-dir "$build/benchmarks"
          --out-dir "$trace_out/$variant" --mem-profiles "$MEM_PROFILES"
          --max-trace-time-sec "$MAX_TRACE_TIME_SEC"
          --repeat "$REPEAT")
        if [[ -n "$N_THREADS" ]]; then args+=(--n-threads "$N_THREADS"); fi
        if [[ -n "$MLOG_NUMBERS" ]]; then args+=(--mlog-numbers "$MLOG_NUMBERS"); fi
        if [[ "$DRY_RUN" == 1 ]]; then args+=(--dry-run); fi
        if ! TRACE_PATH_FROM=/data/segcache_bin TRACE_PATH_TO="$TRACE_DIR" \
            "$ROOT/artifact/scripts/run_trace_replay_heap_table.sh" "${args[@]}"; then
            failures=$((failures + 1))
        fi

        case_summary="$trace_out/$variant/summary.csv"
        if [[ ! -f "$case_summary" ]]; then
            echo "missing summary: $case_summary" >&2
            failures=$((failures + 1))
            continue
        fi
        header="$(head -n 1 "$case_summary")"
        if [[ ! -s "$summary" ]]; then
            printf 'variant,ablation,%s\n' "$header" >"$summary"
        fi
        if [[ ! -s "$trace_summary" ]]; then
            printf 'variant,ablation,%s\n' "$header" >"$trace_summary"
        fi
        awk -v variant="$variant" -v ablation="$ablation" \
            'NR > 1 { print variant "," ablation "," $0 }' "$case_summary" \
            >>"$trace_summary"
        awk -v variant="$variant" -v ablation="$ablation" \
            'NR > 1 { print variant "," ablation "," $0 }' "$case_summary" \
            >>"$summary"
    done
    echo "trace $trace summary: $trace_summary"
done

echo "combined summary: $summary"
if [[ "$failures" -gt 0 ]]; then
    echo "failed replay groups: $failures" >&2
    exit 1
fi

artifact_plot_run 5 "$OUT_DIR" "$TRACES_CSV" "$REPEAT"
