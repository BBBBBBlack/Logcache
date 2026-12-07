#!/usr/bin/env bash

artifact_parse_traces() {
    local defaults="$1"
    shift
    TRACES_CSV="${TRACES_CSV:-$defaults}"
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --traces|--trace)
                if [[ $# -lt 2 || -z "$2" ]]; then
                    echo "--traces requires a comma-separated list" >&2
                    return 1
                fi
                TRACES_CSV="$2"
                shift 2
                ;;
            --repeat)
                if [[ $# -lt 2 || ! "$2" =~ ^[1-9][0-9]*$ ]]; then
                    echo "--repeat requires a positive integer" >&2
                    return 1
                fi
                REPEAT="$2"
                shift 2
                ;;
            -h|--help)
                echo "Usage: bash ${BASH_SOURCE[1]} [--traces LIST] [--repeat N]"
                echo "Default paper traces: $defaults"
                exit 0
                ;;
            *) echo "unknown option: $1" >&2; return 1 ;;
        esac
    done
}

artifact_filter_traces() {
    python3 -B "$(dirname "${BASH_SOURCE[0]}")/trace_selection.py" \
        --table "$1" --traces "$TRACES_CSV"
}
