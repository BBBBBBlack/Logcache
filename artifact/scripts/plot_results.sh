#!/usr/bin/env bash
# Source from experiment entries, or invoke with EXP OUT_DIR TRACES REPEAT [LATENCY_DIR].
ARTIFACT_PLOT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [[ -z "${PLOT_PYTHON:-}" ]]; then
    if [[ -x "$ARTIFACT_PLOT_ROOT/.venv/bin/python" ]]; then
        PLOT_PYTHON="$ARTIFACT_PLOT_ROOT/.venv/bin/python"
    else
        PLOT_PYTHON=python3
    fi
fi

artifact_plot_check() {
    [[ "${DRY_RUN:-0}" == 1 || "${PLOT:-1}" == 0 ]] && return 0
    "$PLOT_PYTHON" -B "$ARTIFACT_PLOT_ROOT/pictures/plot_common.py" --check-deps
}

artifact_plot_run() {
    [[ "${DRY_RUN:-0}" == 1 || "${PLOT:-1}" == 0 ]] && return 0
    local experiment="$1" out="$2" traces="$3" repeat="$4"
    local script summary=summary.csv
    case "$experiment" in
        1|6|7) script=iops.py ;;
        2) script=plot_normalized_iops_style.py ;;
        3) script=missratio.py ;;
        4) script=plot_box_latency.py ;;
        5) script=plot_ablation.py ;;
        8) script=plot_k_sweep.py; summary=summary_k_sweep.csv ;;
        9) script=plot_metadata.py ;;
        *) echo "unknown plot experiment: $experiment" >&2; return 1 ;;
    esac
    local args=(--input "$out/$summary" --out-dir "$out/charts"
                --traces "$traces" --repeat "$repeat")
    if [[ "$experiment" == 4 ]]; then
        args+=(--manifest "$out/latency_manifest.csv" --latency-dir "${5:-$out/latency_csv}")
    fi
    "$PLOT_PYTHON" -B "$ARTIFACT_PLOT_ROOT/pictures/exp$experiment/$script" "${args[@]}"
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
    set -euo pipefail
    if [[ "${1:-}" == --check ]]; then
        artifact_plot_check
    else
        artifact_plot_run "$@"
    fi
fi
