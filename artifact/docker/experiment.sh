#!/usr/bin/env bash
set -euo pipefail

if (($# < 1)); then
    echo "Usage: bash artifact/docker/experiment.sh expN [experiment options]" >&2
    exit 2
fi

case "$1" in
    exp[1-9]|exp[1-9].sh)
        EXPERIMENT="${1%.sh}"
        shift
        ;;
    *)
        echo "Expected exp1 ... exp9, got: $1" >&2
        exit 2
        ;;
esac

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
exec bash "$ROOT_DIR/artifact/$EXPERIMENT.sh" "$@"
