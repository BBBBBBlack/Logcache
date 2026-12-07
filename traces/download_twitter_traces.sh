#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "$0")" && pwd -P)"
mode=twitter
output_dir=""
base_url=""
remove_archives=0
clusters=""

usage() {
  cat <<'HELP'
Usage: download_twitter_traces.sh [--output-dir DIR] CLUSTER_ID...
       download_twitter_traces.sh --meta [--output-dir DIR]
       download_twitter_traces.sh --help

Twitter mode downloads selected clusterN.sort.zst files, verifies their
upstream SHA-1 hashes, and extracts clusterN.sort (cluster IDs: 1-54).
Meta mode downloads all five 202401 kvcache_traces_N.csv files, checks
their Content-Length, and creates names readable by wcMeta.

Options:
  --meta               Download Meta KV 202401 instead of Twitter
  --output-dir DIR     Destination (default: traces/TwitterCacheTrace or
                       traces/MetaKV202401, depending on mode)
  --remove-archives    Remove Twitter .zst files after extraction
  --base-url URL       Alternate mirror for the selected dataset
HELP
}

die() {
  printf 'Error: %s\n' "$*" >&2
  exit 1
}

while (($#)); do
  case "$1" in
    --meta)
      mode=meta
      shift
      ;;
    --output-dir|--base-url)
      (($# >= 2)) || die "missing value for $1"
      if [[ "$1" == "--output-dir" ]]; then
        output_dir="$2"
      else
        base_url="$2"
      fi
      shift 2
      ;;
    --remove-archives)
      remove_archives=1
      shift
      ;;
    --help|-h)
      usage
      exit 0
      ;;
    --*)
      die "unknown option: $1"
      ;;
    *)
      [[ "$1" =~ ^[0-9]+$ ]] || die "invalid cluster ID: $1"
      cluster=$((10#$1))
      ((cluster >= 1 && cluster <= 54)) || die "cluster ID must be 1 through 54: $1"
      clusters="$clusters $cluster"
      shift
      ;;
  esac
done

if [[ "$mode" == twitter ]]; then
  [[ -n "$clusters" ]] || { usage >&2; exit 2; }
  if [[ -z "$output_dir" ]]; then
    output_dir="$script_dir/TwitterCacheTrace"
  fi
  if [[ -z "$base_url" ]]; then
    base_url="https://ftp.pdl.cmu.edu/pub/datasets/twemcacheWorkload/open_source"
  fi
  for required in curl zstd sha1sum awk mktemp; do
    command -v "$required" >/dev/null 2>&1 || die "missing required command: $required"
  done
else
  [[ -z "$clusters" ]] || die "cluster IDs cannot be used with --meta"
  ((remove_archives == 0)) || die "--remove-archives applies only to Twitter"
  if [[ -z "$output_dir" ]]; then
    output_dir="$script_dir/MetaKV202401"
  fi
  if [[ -z "$base_url" ]]; then
    base_url="https://cachelib-workload-sharing.s3.amazonaws.com/pub/kvcache/202401"
  fi
  for required in curl stat awk tr readlink; do
    command -v "$required" >/dev/null 2>&1 || die "missing required command: $required"
  done
fi

[[ -n "$output_dir" && -n "$base_url" ]] || die "paths and URL must not be empty"
mkdir -p -- "$output_dir/.downloads"
output_dir="$(cd -- "$output_dir" && pwd -P)"
archive_dir="$output_dir/.downloads"

if [[ "$mode" == meta ]]; then
  for day in 1 2 3 4 5; do
    name="kvcache_traces_$day.csv"
    csv="$output_dir/$name"
    alias="$output_dir/kvcache_traces_$day"
    partial_csv="$archive_dir/$name.part"
    url="$base_url/$name"

    expected="$(curl --fail --silent --show-error --location --head \
      --retry 5 --retry-delay 3 --max-time 60 "$url" |
      tr -d '\r' | awk 'tolower($1) == "content-length:" {size=$2} END {print size}')"
    [[ "$expected" =~ ^[0-9]+$ ]] && ((expected > 0)) ||
      die "cannot determine Content-Length for $url"

    if [[ -f "$csv" ]]; then
      actual="$(stat -c %s "$csv")"
      [[ "$actual" == "$expected" ]] ||
        die "existing file has wrong size: $csv ($actual != $expected)"
      printf 'Already downloaded: %s\n' "$csv"
    else
      if [[ -f "$partial_csv" ]] && [[ "$(stat -c %s "$partial_csv")" == "$expected" ]]; then
        printf 'Using completed partial download: %s\n' "$partial_csv"
      else
        printf 'Downloading %s (%s bytes)\n' "$name" "$expected"
        curl --fail --location --retry 5 --retry-delay 3 --continue-at - \
          --output "$partial_csv" "$url"
      fi
      actual="$(stat -c %s "$partial_csv")"
      [[ "$actual" == "$expected" ]] ||
        die "download size mismatch: $partial_csv ($actual != $expected)"
      mv -- "$partial_csv" "$csv"
    fi

    if [[ -e "$alias" || -L "$alias" ]]; then
      [[ "$alias" -ef "$csv" ]] || die "existing wcMeta input does not match $csv: $alias"
    else
      ln -s -- "$name" "$alias"
    fi
  done
  printf 'Trace directory for wcMeta --input-dir: %s\n' "$output_dir"
  exit 0
fi

manifest="$(mktemp)"
partial_output=""
cleanup() {
  rm -f -- "$manifest"
  if [[ -n "$partial_output" ]]; then
    rm -f -- "$partial_output"
  fi
}
trap cleanup EXIT

printf 'Downloading SHA-1 manifest from %s\n' "$base_url/sha1sum"
curl --fail --location --retry 5 --retry-delay 3 \
  --output "$manifest" "$base_url/sha1sum"

for cluster in $clusters; do
  name="cluster$cluster.sort.zst"
  archive="$archive_dir/$name"
  partial_archive="$archive.part"
  trace="$output_dir/cluster$cluster.sort"

  if [[ -f "$trace" ]]; then
    printf 'Already extracted: %s\n' "$trace"
    continue
  fi

  expected="$(awk -v name="$name" '$2 == name {print $1; exit}' "$manifest")"
  [[ "$expected" =~ ^[0-9a-fA-F]{40}$ ]] || die "SHA-1 entry missing for $name"

  if [[ ! -f "$archive" ]]; then
    printf 'Downloading %s\n' "$name"
    curl --fail --location --retry 5 --retry-delay 3 --continue-at - \
      --output "$partial_archive" "$base_url/$name"
    actual="$(sha1sum "$partial_archive" | awk '{print $1}')"
    [[ "$actual" == "$expected" ]] || die "SHA-1 mismatch for $partial_archive"
    mv -- "$partial_archive" "$archive"
  fi

  actual="$(sha1sum "$archive" | awk '{print $1}')"
  [[ "$actual" == "$expected" ]] || die "SHA-1 mismatch for $archive"

  partial_output="$(mktemp "$output_dir/.cluster$cluster.sort.XXXXXX")"
  printf 'Extracting %s -> %s\n' "$archive" "$trace"
  zstd -q -dc "$archive" > "$partial_output"
  ln -- "$partial_output" "$trace"
  rm -- "$partial_output"
  partial_output=""

  if ((remove_archives)); then
    rm -- "$archive"
  fi
done

printf 'Trace directory for wc --input-dir: %s\n' "$output_dir"
