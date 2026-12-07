#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT_DIR/build/benchmarks}"
OUT_DIR="${OUT_DIR:-}"
#TIMESTAMP="${TIMESTAMP:-$(date +%Y%m%d_%H%M%S)}"
TIMESTAMP="${TIMESTAMP:-$(date +%Y%m%d)}"
METHODS_CSV="${METHODS_CSV:-mlog}"
DRY_RUN="${DRY_RUN:-0}"
TABLE_FILE=""
MAX_TRACE_TIME_SEC="${MAX_TRACE_TIME_SEC:-}"
LATENCY_LOGGING="${LATENCY_LOGGING:-}"
SKIP_CASES_CSV="${SKIP_CASES_CSV:-}"
REPEAT="${REPEAT:-1}"
TRACE_PATH_FROM="${TRACE_PATH_FROM:-/data/segcache_bin}"
TRACE_PATH_TO="${TRACE_PATH_TO:-/mnt/data/segbin}"
N_THREADS_CSV="${N_THREADS_CSV:-}"
MLOG_NUMBERS_CSV="${MLOG_NUMBERS_CSV:-}"
MEM_PROFILES_CSV="${MEM_PROFILES_CSV:-wss,largemem,smallmem}"

usage() {
  cat <<'EOF'
Usage:
  artifact/scripts/run_trace_replay_heap_table.sh --table FILE [--methods m1,m2] [--build-dir DIR] [--out-dir DIR] [--max-trace-time-sec N] [--latency-logging yes|no] [--n-threads LIST] [--mlog-numbers LIST] [--mem-profiles LIST] [--repeat N] [--skip-cases LIST] [--dry-run]

Table format:
  Required columns: cluster,wss,largemem,smallmem
  Delimiter can be comma, tab, or spaces.
  cluster can be like: 13, cluster13, meta

Skip cases format:
  --skip-cases 'method:trace:profile,...'
  Example:
    --skip-cases 'segcache:3:wss,segcache:3:largemem'
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --table)
      [[ $# -ge 2 ]] || { echo "missing value for --table" >&2; exit 1; }
      TABLE_FILE="$2"
      shift 2
      ;;
    --methods)
      [[ $# -ge 2 ]] || { echo "missing value for --methods" >&2; exit 1; }
      METHODS_CSV="$2"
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
    --max-trace-time-sec)
      [[ $# -ge 2 ]] || { echo "missing value for --max-trace-time-sec" >&2; exit 1; }
      MAX_TRACE_TIME_SEC="$2"
      shift 2
      ;;
    --latency-logging)
      [[ $# -ge 2 ]] || { echo "missing value for --latency-logging" >&2; exit 1; }
      LATENCY_LOGGING="$2"
      shift 2
      ;;
    --n-threads|--n-thread)
      [[ $# -ge 2 ]] || { echo "missing value for --n-threads" >&2; exit 1; }
      N_THREADS_CSV="$2"
      shift 2
      ;;
    --mlog-numbers|--mlog-number)
      [[ $# -ge 2 ]] || { echo "missing value for --mlog-numbers" >&2; exit 1; }
      MLOG_NUMBERS_CSV="$2"
      shift 2
      ;;
    --mem-profiles)
      [[ $# -ge 2 ]] || { echo "missing value for --mem-profiles" >&2; exit 1; }
      MEM_PROFILES_CSV="$2"
      shift 2
      ;;
    --repeat)
      [[ $# -ge 2 ]] || { echo "missing value for --repeat" >&2; exit 1; }
      REPEAT="$2"
      shift 2
      ;;
    --skip-cases)
      [[ $# -ge 2 ]] || { echo "missing value for --skip-cases" >&2; exit 1; }
      SKIP_CASES_CSV="$2"
      shift 2
      ;;
    --dry-run)
      DRY_RUN=1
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

if [[ -z "$TABLE_FILE" ]]; then
  echo "[ERROR] --table is required" >&2
  exit 1
fi
if [[ ! -f "$TABLE_FILE" ]]; then
  echo "[ERROR] table file not found: $TABLE_FILE" >&2
  exit 1
fi
if [[ -z "$OUT_DIR" ]]; then
  OUT_DIR="$ROOT_DIR/artifact/results/replay/$TIMESTAMP"
fi
if [[ -n "$MAX_TRACE_TIME_SEC" && ! "$MAX_TRACE_TIME_SEC" =~ ^[0-9]+$ ]]; then
  echo "[ERROR] --max-trace-time-sec must be an unsigned integer" >&2
  exit 1
fi
if [[ -n "$LATENCY_LOGGING" ]]; then
  case "$LATENCY_LOGGING" in
    yes|no|true|false) ;;
    *)
      echo "[ERROR] --latency-logging must be one of: yes,no,true,false" >&2
      exit 1
      ;;
  esac
fi
if [[ ! "$REPEAT" =~ ^[0-9]+$ || "$REPEAT" -lt 1 ]]; then
  echo "[ERROR] --repeat must be a positive integer" >&2
  exit 1
fi

IFS=',' read -r -a METHODS <<<"$METHODS_CSV"
IFS=',' read -r -a SKIP_CASES <<<"$SKIP_CASES_CSV"
IFS=',' read -r -a MEM_PROFILES <<<"$MEM_PROFILES_CSV"
IFS=',' read -r -a N_THREADS <<<"$N_THREADS_CSV"
IFS=',' read -r -a MLOG_NUMBERS <<<"$MLOG_NUMBERS_CSV"

normalize_profile_key() {
  local raw="$1"
  local s
  s="$(printf '%s' "$raw" | tr '[:upper:]' '[:lower:]')"
  s="${s//$'\r'/}"
  s="${s//[[:space:]]/}"
  case "$s" in
    wss|largemem|smallmem) echo "$s"; return 0 ;;
    *) return 1 ;;
  esac
}

normalize_int_token() {
  local raw="$1"
  local s
  s="$(printf '%s' "$raw")"
  s="${s//$'\r'/}"
  s="${s//[[:space:]]/}"
  printf '%s' "$s"
}

validate_mem_profiles() {
  local p normalized
  if [[ ${#MEM_PROFILES[@]} -eq 0 ]]; then
    echo "[ERROR] --mem-profiles must not be empty" >&2
    exit 1
  fi

  for p in "${MEM_PROFILES[@]}"; do
    if ! normalized="$(normalize_profile_key "$p")"; then
      echo "[ERROR] invalid mem profile: '$p' (allowed: wss,largemem,smallmem)" >&2
      exit 1
    fi
    if [[ -n "${seen_profiles[$normalized]:-}" ]]; then
      continue
    fi
    seen_profiles[$normalized]=1
    normalized_profiles+=("$normalized")
  done
  MEM_PROFILES=("${normalized_profiles[@]}")
}

declare -A seen_profiles=()
normalized_profiles=()
validate_mem_profiles

validate_int_values() {
  local -n input_arr="$1"
  local -n output_arr="$2"
  local label="$3"
  local token norm
  local -A seen=()

  if [[ ${#input_arr[@]} -eq 0 || ( ${#input_arr[@]} -eq 1 && -z "${input_arr[0]}" ) ]]; then
    output_arr=("")
    return 0
  fi

  for token in "${input_arr[@]}"; do
    norm="$(normalize_int_token "$token")"
    if [[ -z "$norm" ]]; then
      continue
    fi
    if [[ ! "$norm" =~ ^[0-9]+$ || "$norm" -lt 1 ]]; then
      echo "[ERROR] invalid ${label} value: '$token' (must be positive integer)" >&2
      exit 1
    fi
    if [[ -n "${seen[$norm]:-}" ]]; then
      continue
    fi
    seen[$norm]=1
    output_arr+=("$norm")
  done

  if [[ ${#output_arr[@]} -eq 0 ]]; then
    echo "[ERROR] ${label} list is empty after parsing" >&2
    exit 1
  fi
}

N_THREAD_VALUES=()
MLOG_NUMBER_VALUES=()
validate_int_values N_THREADS N_THREAD_VALUES "n-threads"
validate_int_values MLOG_NUMBERS MLOG_NUMBER_VALUES "mlog-numbers"

HAS_N_THREAD_SWEEP=0
HAS_MLOG_NUMBER_SWEEP=0
if [[ ! ( ${#N_THREAD_VALUES[@]} -eq 1 && -z "${N_THREAD_VALUES[0]}" ) ]]; then
  HAS_N_THREAD_SWEEP=1
fi
if [[ ! ( ${#MLOG_NUMBER_VALUES[@]} -eq 1 && -z "${MLOG_NUMBER_VALUES[0]}" ) ]]; then
  HAS_MLOG_NUMBER_SWEEP=1
fi

BUILD_DIR="$(realpath "$BUILD_DIR")"

declare -A BIN_BY_METHOD=(
  [segcache]="$BUILD_DIR/trace_replay_seg"
  [mlog]="$BUILD_DIR/trace_replay_mlog"
  [slab]="$BUILD_DIR/trace_replay_slab"
  [LHD]="$BUILD_DIR/trace_replay_LHD"
)

declare -A CONF_BY_METHOD=(
  [segcache]="$BUILD_DIR/trace_replay_seg.conf"
  [mlog]="$BUILD_DIR/trace_replay_mlog.conf"
  [slab]="$BUILD_DIR/trace_replay_slab.conf"
  [LHD]="$BUILD_DIR/trace_replay_LHD.conf"
)

declare -A MEM_KEY_BY_METHOD=(
  [segcache]="heap_mem"
  [mlog]="mlog_heap_mem"
  [slab]="slab_mem"
  [LHD]="heap_mem"
)

normalize_trace_key() {
  local raw="$1"
  local s
  s="$(printf '%s' "$raw" | tr '[:upper:]' '[:lower:]')"
  s="${s//$'\r'/}"
  s="${s//[[:space:]]/}"
  if [[ "$s" =~ ^cluster([0-9]+)$ ]]; then
    echo "${BASH_REMATCH[1]}"
    return 0
  fi
  if [[ "$s" =~ ^[0-9]+$ ]]; then
    echo "$s"
    return 0
  fi
  if [[ "$s" =~ ^meta ]]; then
    echo "meta"
    return 0
  fi
  return 1
}

should_skip_case() {
  local method="$1"
  local trace="$2"
  local profile="$3"
  local entry e_method e_trace_raw e_trace e_profile_raw e_profile

  if [[ ${#SKIP_CASES[@]} -eq 0 ]]; then
    return 1
  fi

  for entry in "${SKIP_CASES[@]}"; do
    entry="${entry//[[:space:]]/}"
    [[ -z "$entry" ]] && continue
    IFS=':' read -r e_method e_trace_raw e_profile_raw <<<"$entry"
    if [[ -z "$e_method" || -z "$e_trace_raw" || -z "$e_profile_raw" ]]; then
      continue
    fi

    e_method="$(printf '%s' "$e_method" | tr '[:upper:]' '[:lower:]')"
    if ! e_trace="$(normalize_trace_key "$e_trace_raw")"; then
      continue
    fi
    if ! e_profile="$(normalize_profile_key "$e_profile_raw")"; then
      continue
    fi

    if [[ "$method" == "$e_method" && "$trace" == "$e_trace" && "$profile" == "$e_profile" ]]; then
      return 0
    fi
  done
  return 1
}

extract_trace_pair() {
  local conf_file="$1"
  local target_trace="$2"

  awk -v want="$target_trace" '
  function trace_key_from_path(path, base, n, segs) {
    n = split(path, segs, "/");
    base = segs[n];
    if (match(base, /^cluster([0-9]+)\.bin$/, m)) return m[1];
    if (base == "meta202401.bin") return "meta";
    sub(/\.bin$/, "", base);
    return base;
  }
  BEGIN { pending_key = ""; pending_path = ""; found = 0; }
  {
    if ($0 ~ /^[[:space:]]*#?[[:space:]]*trace_path:[[:space:]]*/) {
      line = $0;
      sub(/^[[:space:]]*#?[[:space:]]*trace_path:[[:space:]]*/, "", line);
      sub(/[[:space:]]+$/, "", line);
      pending_path = line;
      pending_key = trace_key_from_path(line);
      next;
    }
    if ($0 ~ /^[[:space:]]*#?[[:space:]]*default_ttl_list:[[:space:]]*/) {
      line = $0;
      sub(/^[[:space:]]*#?[[:space:]]*default_ttl_list:[[:space:]]*/, "", line);
      sub(/[[:space:]]+$/, "", line);
      if (pending_key == want) {
        print pending_path "\t" line;
        found = 1;
        exit;
      }
      pending_key = "";
      pending_path = "";
    }
  }
  END { if (!found) exit 1; }
  ' "$conf_file"
}

remap_trace_path() {
  local path="$1"
  if [[ -n "$TRACE_PATH_FROM" && -n "$TRACE_PATH_TO" &&
        "$path" == "$TRACE_PATH_FROM/"* ]]; then
    printf '%s\n' "${TRACE_PATH_TO}${path#$TRACE_PATH_FROM}"
  else
    printf '%s\n' "$path"
  fi
}

write_temp_conf() {
  local src_conf="$1"
  local target_trace="$2"
  local mem_key="$3"
  local mem_value="$4"
  local dst_conf="$5"
  local override_max_trace_time_sec="${6:-}"
  local override_latency_logging="${7:-}"
  local override_n_thread="${8:-}"
  local override_mlog_number="${9:-}"
  local pair path ttl

  pair="$(extract_trace_pair "$src_conf" "$target_trace")" || return 1
  path="${pair%%$'\t'*}"
  ttl="${pair#*$'\t'}"
  path="$(remap_trace_path "$path")"
  if [[ "$path" != /* ]]; then path="$ROOT_DIR/$path"; fi

  awk -v active_path="$path" -v active_ttl="$ttl" -v mem_key="$mem_key" -v mem_value="$mem_value" \
      -v override_max_trace_time_sec="$override_max_trace_time_sec" \
      -v override_latency_logging="$override_latency_logging" \
      -v override_n_thread="$override_n_thread" \
      -v override_mlog_number="$override_mlog_number" '
  {
    if ($0 ~ /^[[:space:]]*#?[[:space:]]*trace_path:[[:space:]]*/ ||
        $0 ~ /^[[:space:]]*#?[[:space:]]*default_ttl_list:[[:space:]]*/ ||
        $0 ~ /^[[:space:]]*#?[[:space:]]*(heap_mem|mlog_heap_mem|slab_mem):[[:space:]]*/ ||
        $0 ~ ("^[[:space:]]*#?[[:space:]]*" mem_key ":[[:space:]]*") ||
        (override_n_thread != "" && $0 ~ /^[[:space:]]*#?[[:space:]]*n_thread:[[:space:]]*/) ||
        (override_mlog_number != "" && $0 ~ /^[[:space:]]*#?[[:space:]]*mlog_number:[[:space:]]*/) ||
        (override_max_trace_time_sec != "" && $0 ~ /^[[:space:]]*#?[[:space:]]*max_trace_time_sec:[[:space:]]*/) ||
        (override_latency_logging != "" && $0 ~ /^[[:space:]]*#?[[:space:]]*latency_logging:[[:space:]]*/)) {
      line = $0;
      sub(/^[[:space:]]*#?[[:space:]]*/, "", line);
      print "# " line;
    } else {
      print $0;
    }
  }
  END {
    print "";
    print "trace_path: " active_path;
    print "default_ttl_list: " active_ttl;
    print mem_key ": " mem_value;
    if (override_n_thread != "") {
      print "n_thread: " override_n_thread;
    }
    if (override_mlog_number != "") {
      print "mlog_number: " override_mlog_number;
    }
    if (override_max_trace_time_sec != "") {
      print "max_trace_time_sec: " override_max_trace_time_sec;
    }
    if (override_latency_logging != "") {
      print "latency_logging: " override_latency_logging;
    }
  }
  ' "$src_conf" >"$dst_conf"
}

parse_table_rows() {
  local table_file="$1"
  local out_file="$2"
  awk '
  function clean(s) {
    sub(/^\357\273\277/, "", s);  # UTF-8 BOM
    gsub(/\r/, "", s);            # CRLF compatibility
    gsub(/^[[:space:]]+/, "", s);
    gsub(/[[:space:]]+$/, "", s);
    gsub(/^"/, "", s);
    gsub(/"$/, "", s);
    return s;
  }
  function hnorm(s) {
    s = clean(s);
    s = tolower(s);
    gsub(/[^a-z0-9]/, "", s);
    return s;
  }
  BEGIN { FS = "[,\t ]+"; OFS = "\t"; }
  NR == 1 {
    for (i = 1; i <= NF; i++) {
      header[hnorm($i)] = i;
    }
    if (!("cluster" in header) || !("wss" in header) || !("largemem" in header) || !("smallmem" in header)) {
      print "table header must contain: cluster,wss,largemem,smallmem" > "/dev/stderr";
      exit 2;
    }
    next;
  }
  {
    if ($0 ~ /^[[:space:]]*$/ || $0 ~ /^[[:space:]]*#/) next;
    cluster = clean($(header["cluster"]));
    wss = clean($(header["wss"]));
    largemem = clean($(header["largemem"]));
    smallmem = clean($(header["smallmem"]));
    if (cluster == "" && wss == "" && largemem == "" && smallmem == "") next;
    print cluster, wss, largemem, smallmem;
  }
  ' "$table_file" >"$out_file"
}

extract_metrics() {
  local log_file="$1"
  awk '
  match($0, /total benchmark runtime:[[:space:]]*([0-9.]+)[[:space:]]*s,[[:space:]]*throughput[[:space:]]*([0-9.]+)[[:space:]]*M[[:space:]]*QPS/, m) {
    runtime = m[1];
    thr = m[2];
  }
  match($0, /average operation latency:[[:space:]]*([0-9.]+)[[:space:]]*ns,[[:space:]]*miss ratio[[:space:]]*([0-9.]+)/, m) {
    lat = m[1];
    miss = m[2];
  }
  match($0, /Number of requests:[[:space:]]*([0-9]+),[[:space:]]*Number of miss:[[:space:]]*([0-9]+)[[:space:]]*Throughput without miss requests:[[:space:]]*([0-9.]+)[[:space:]]*M[[:space:]]*QPS/, m) {
    n_req = m[1];
    n_miss = m[2];
    thr_wo_miss = m[3];
  }
  match($0, /sampled overall latency samples=([0-9]+)[[:space:]]+p50=([0-9]+)ns[[:space:]]+p95=([0-9]+)ns[[:space:]]+p99=([0-9]+)ns[[:space:]]+max=([0-9]+)ns/, m) {
    overall_lat_samples = m[1];
    overall_p50 = m[2];
    overall_p95 = m[3];
    overall_p99 = m[4];
    overall_max = m[5];
  }
  END {
    printf "%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n",
           runtime, thr, lat, miss, n_req, n_miss, thr_wo_miss,
           overall_lat_samples, overall_p50, overall_p95, overall_p99, overall_max;
  }' "$log_file"
}

for method in "${METHODS[@]}"; do
  if [[ -z "${BIN_BY_METHOD[$method]:-}" || -z "${CONF_BY_METHOD[$method]:-}" || -z "${MEM_KEY_BY_METHOD[$method]:-}" ]]; then
    echo "[ERROR] unsupported method: $method (supported: segcache,mlog,slab,LHD)" >&2
    exit 1
  fi
  if [[ ! -x "${BIN_BY_METHOD[$method]}" ]]; then
    echo "[ERROR] missing executable: ${BIN_BY_METHOD[$method]}" >&2
    exit 1
  fi
  if [[ ! -f "${CONF_BY_METHOD[$method]}" ]]; then
    echo "[ERROR] missing conf: ${CONF_BY_METHOD[$method]}" >&2
    exit 1
  fi
done

mkdir -p "$OUT_DIR/runtime"
OUT_DIR="$(realpath "$OUT_DIR")"
for method in "${METHODS[@]}"; do
  mkdir -p "$OUT_DIR/$method"
done

rows_file="$(mktemp "${TMPDIR:-/tmp}/trace_heap_table_rows_XXXX.tsv")"
trap 'rm -f "$rows_file"' EXIT
parse_table_rows "$TABLE_FILE" "$rows_file"
mapfile -t TABLE_ROWS <"$rows_file"

if [[ ${#TABLE_ROWS[@]} -eq 0 ]]; then
  echo "[ERROR] no data rows found in table: $TABLE_FILE" >&2
  exit 1
fi

SUMMARY_FILE="$OUT_DIR/summary.csv"
if [[ "${CAPTURE_LATENCY_MANIFEST:-0}" == 1 ]]; then
  echo "method,trace,mem_profile,sweep,run,n_thread,mlog_number,status,file" >"$OUT_DIR/latency_manifest.csv"
fi
echo "method,trace,mem_profile,sweep,run,n_thread,mlog_number,heap_mem,status,runtime_s,throughput_mqps,avg_latency_ns,miss_ratio,n_req,n_miss,throughput_wo_miss_mqps,overall_lat_samples,overall_p50_ns,overall_p95_ns,overall_p99_ns,overall_max_ns,log_file" >"$SUMMARY_FILE"

echo "table file: $TABLE_FILE"
echo "methods: $METHODS_CSV"
echo "output dir: $OUT_DIR"
echo "dry run: $DRY_RUN"
echo "repeat: $REPEAT"
echo "mem profiles: ${MEM_PROFILES[*]}"
if [[ -n "$MAX_TRACE_TIME_SEC" ]]; then
  echo "max_trace_time_sec override: $MAX_TRACE_TIME_SEC"
fi
if [[ -n "$LATENCY_LOGGING" ]]; then
  echo "latency_logging override: $LATENCY_LOGGING"
fi
if [[ "$HAS_N_THREAD_SWEEP" -eq 1 ]]; then
  echo "n_threads sweep: ${N_THREAD_VALUES[*]}"
fi
if [[ "$HAS_MLOG_NUMBER_SWEEP" -eq 1 ]]; then
  echo "mlog_numbers sweep: ${MLOG_NUMBER_VALUES[*]}"
fi
if [[ -n "$SKIP_CASES_CSV" ]]; then
  echo "skip cases: $SKIP_CASES_CSV"
fi
echo

total_cnt=0
fail_cnt=0

for method in "${METHODS[@]}"; do
  bin="${BIN_BY_METHOD[$method]}"
  conf="${CONF_BY_METHOD[$method]}"
  mem_key="${MEM_KEY_BY_METHOD[$method]}"

  point_sweeps=()
  point_n_threads=()
  point_mlog_numbers=()
  if [[ "$HAS_N_THREAD_SWEEP" -eq 1 ]]; then
    for n_thread_value in "${N_THREAD_VALUES[@]}"; do
      point_sweeps+=("n_thread")
      point_n_threads+=("$n_thread_value")
      point_mlog_numbers+=("")
    done
  fi
  if [[ "$method" == "mlog" && "$HAS_MLOG_NUMBER_SWEEP" -eq 1 ]]; then
    for mlog_number_value in "${MLOG_NUMBER_VALUES[@]}"; do
      point_sweeps+=("mlog_number")
      point_n_threads+=("")
      point_mlog_numbers+=("$mlog_number_value")
    done
  fi
  if [[ ${#point_sweeps[@]} -eq 0 ]]; then
    point_sweeps+=("default")
    point_n_threads+=("")
    point_mlog_numbers+=("")
  fi

  for row in "${TABLE_ROWS[@]}"; do
    IFS=$'\t' read -r cluster_raw wss largemem smallmem <<<"$row"
    if ! trace="$(normalize_trace_key "$cluster_raw")"; then
      echo "[ERROR] invalid cluster value in table: $cluster_raw" >&2
      exit 1
    fi

    for mem_profile in "${MEM_PROFILES[@]}"; do
      case "$mem_profile" in
        wss) heap_mem="$wss" ;;
        largemem) heap_mem="$largemem" ;;
        smallmem) heap_mem="$smallmem" ;;
      esac

      if [[ ! "$heap_mem" =~ ^[0-9]+$ ]]; then
        echo "[ERROR] heap_mem must be integer, found '$heap_mem' for trace=$trace profile=$mem_profile" >&2
        exit 1
      fi

      for point_idx in "${!point_sweeps[@]}"; do
        sweep="${point_sweeps[$point_idx]}"
        n_thread_value="${point_n_threads[$point_idx]}"
        mlog_number_value="${point_mlog_numbers[$point_idx]}"

        for ((run_idx = 1; run_idx <= REPEAT; run_idx++)); do
          total_cnt=$((total_cnt + 1))

          if should_skip_case "$method" "$trace" "$mem_profile"; then
            echo "[SKIP] ${method} trace=${trace} profile=${mem_profile} sweep=${sweep} run=${run_idx}"
            echo "${method},${trace},${mem_profile},${sweep},${run_idx},${n_thread_value},${mlog_number_value},${heap_mem},skipped,,,,,,,,,,,,," >>"$SUMMARY_FILE"
            continue
          fi

          log_base="trace_${trace}_${mem_profile}_${sweep}"
          if [[ -n "$n_thread_value" ]]; then
            log_base="${log_base}_nth${n_thread_value}"
          fi
          if [[ -n "$mlog_number_value" ]]; then
            log_base="${log_base}_mln${mlog_number_value}"
          fi
          if [[ "$REPEAT" -eq 1 ]]; then
            log_file="$OUT_DIR/$method/${log_base}.log"
          else
            log_file="$OUT_DIR/$method/${log_base}_run${run_idx}.log"
          fi
          tmp_conf="$(mktemp "${TMPDIR:-/tmp}/trace_heap_${method}_${trace}_${mem_profile}_${sweep}_${run_idx}_XXXX.conf")"

          if ! write_temp_conf "$conf" "$trace" "$mem_key" "$heap_mem" "$tmp_conf" "$MAX_TRACE_TIME_SEC" "$LATENCY_LOGGING" "$n_thread_value" "$mlog_number_value"; then
            echo "[FAIL] ${method} trace=${trace} profile=${mem_profile} sweep=${sweep} run=${run_idx}: trace not found in $conf" | tee -a "$log_file"
            echo "${method},${trace},${mem_profile},${sweep},${run_idx},${n_thread_value},${mlog_number_value},${heap_mem},missing_trace,,,,,,,,,,,,,${log_file}" >>"$SUMMARY_FILE"
            rm -f "$tmp_conf"
            fail_cnt=$((fail_cnt + 1))
            continue
          fi

          echo "[RUN ] ${method} trace=${trace} profile=${mem_profile} sweep=${sweep} run=${run_idx}/${REPEAT} heap=${heap_mem} n_thread=${n_thread_value:-default} mlog_number=${mlog_number_value:-default}"
          if [[ "$DRY_RUN" == "1" ]]; then
            echo "[DRY-RUN] $bin $tmp_conf" | tee "$log_file"
            echo "${method},${trace},${mem_profile},${sweep},${run_idx},${n_thread_value},${mlog_number_value},${heap_mem},dry_run,,,,,,,,,,,,,${log_file}" >>"$SUMMARY_FILE"
            rm -f "$tmp_conf"
            continue
          fi

          set +e
          (
            cd "$OUT_DIR/runtime"
            exec "$bin" "$tmp_conf"
          ) >"$log_file" 2>&1 &
          replay_pid=$!
          wait "$replay_pid"
          rc=$?
          set -e

          rm -f "$tmp_conf"

          if [[ $rc -ne 0 ]]; then
            echo "${method},${trace},${mem_profile},${sweep},${run_idx},${n_thread_value},${mlog_number_value},${heap_mem},failed(${rc}),,,,,,,,,,,,,${log_file}" >>"$SUMMARY_FILE"
            echo "[FAIL] ${method} trace=${trace} profile=${mem_profile} sweep=${sweep} run=${run_idx} exit_code=$rc (see $log_file)"
            fail_cnt=$((fail_cnt + 1))
            continue
          fi

          metrics="$(extract_metrics "$log_file")"
          IFS=',' read -r runtime_s throughput_mqps avg_latency_ns miss_ratio n_req n_miss throughput_wo_miss_mqps overall_lat_samples overall_p50_ns overall_p95_ns overall_p99_ns overall_max_ns <<<"$metrics"
          status="ok"
          if [[ -z "$runtime_s" || -z "$throughput_mqps" || -z "$avg_latency_ns" || -z "$miss_ratio" ]]; then
            status="metrics_missing"
            fail_cnt=$((fail_cnt + 1))
          fi
          if [[ "${CAPTURE_LATENCY_MANIFEST:-0}" == 1 ]]; then
            for latency_file in "$OUT_DIR/runtime/"*.lat.pid"$replay_pid".t*.csv; do
              [[ -f "$latency_file" ]] || continue
              printf '%s,%s,%s,%s,%s,%s,%s,%s,%s\n' \
                "$method" "$trace" "$mem_profile" "$sweep" "$run_idx" \
                "$n_thread_value" "$mlog_number_value" "$status" "${latency_file##*/}" \
                >>"$OUT_DIR/latency_manifest.csv"
            done
          fi
          echo "${method},${trace},${mem_profile},${sweep},${run_idx},${n_thread_value},${mlog_number_value},${heap_mem},${status},${runtime_s},${throughput_mqps},${avg_latency_ns},${miss_ratio},${n_req},${n_miss},${throughput_wo_miss_mqps},${overall_lat_samples},${overall_p50_ns},${overall_p95_ns},${overall_p99_ns},${overall_max_ns},${log_file}" >>"$SUMMARY_FILE"
        done
      done
    done
  done
done

echo
echo "completed: $((total_cnt - fail_cnt))/${total_cnt} successful"
echo "summary: $SUMMARY_FILE"

if [[ "$DRY_RUN" != "1" && $fail_cnt -gt 0 ]]; then
  exit 1
fi
