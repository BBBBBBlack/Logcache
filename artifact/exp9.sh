#!/usr/bin/env bash
ARTIFACT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec python3 "$ARTIFACT_DIR/scripts/measure_cache_memory.py" "$@" --plot
