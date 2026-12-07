#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
IMAGE="${ARTIFACT_DOCKER_IMAGE:-logcache-artifact:local}"
HOST_TRACE_DIR="${ARTIFACT_TRACE_DIR:-/mnt/data/segbin}"
HOST_BUILD_DIR="${ARTIFACT_DOCKER_BUILD_DIR:-$ROOT_DIR/artifact/docker-output/build}"
HOST_RESULTS_DIR="${ARTIFACT_DOCKER_RESULTS_DIR:-$ROOT_DIR/artifact/docker-output/results}"
REBUILD=0

usage() {
    cat <<'HELP'
Usage: bash artifact/docker/run.sh [--rebuild]

Builds logcache-artifact:local if absent, then opens a shell in the container.
--rebuild forces a new build even when the image already exists.
Examples:
  bash artifact/docker/run.sh
  bash artifact/docker/run.sh --rebuild

Inside the container:
  bash artifact/docker/experiment.sh exp1 --traces 26 --repeat 1

Optional environment:
  ARTIFACT_TRACE_DIR            Host directory containing cluster*.bin and meta202401.bin
  ARTIFACT_DOCKER_IMAGE         Image tag (default: logcache-artifact:local)
  ARTIFACT_DOCKER_BUILD_DIR     Host directory for Exp4/5/8 builds
  ARTIFACT_DOCKER_RESULTS_DIR   Host directory for CSV, logs and PDFs
HELP
}

while (($#)); do
    case "$1" in
        --rebuild)
            REBUILD=1
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
    shift
done

if ! command -v docker >/dev/null 2>&1; then
    echo "Docker command not found" >&2
    exit 1
fi
if ! docker info >/dev/null 2>&1; then
    echo "Docker daemon is unavailable or access is denied" >&2
    exit 1
fi
if [[ ! -d "$HOST_TRACE_DIR" ]]; then
    echo "Trace directory does not exist: $HOST_TRACE_DIR" >&2
    exit 1
fi
HOST_TRACE_DIR="$(cd "$HOST_TRACE_DIR" && pwd -P)"

if ((REBUILD)) || ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "Building Docker image: $IMAGE"
    docker build -f "$ROOT_DIR/artifact/docker/Dockerfile" -t "$IMAGE" "$ROOT_DIR"
else
    echo "Using existing Docker image: $IMAGE (pass --rebuild to rebuild)"
fi

mkdir -p "$HOST_BUILD_DIR" "$HOST_RESULTS_DIR"
HOST_BUILD_DIR="$(cd "$HOST_BUILD_DIR" && pwd -P)"
HOST_RESULTS_DIR="$(cd "$HOST_RESULTS_DIR" && pwd -P)"

echo "Opening container; results: $HOST_RESULTS_DIR"
RUN_FLAGS=(--rm --interactive)
if [[ -t 0 && -t 1 ]]; then
    RUN_FLAGS+=(--tty)
fi
docker run "${RUN_FLAGS[@]}" \
    --user "$(id -u):$(id -g)" \
    --mount "type=bind,src=$HOST_TRACE_DIR,dst=/mnt/data/segbin,readonly" \
    --mount "type=bind,src=$HOST_BUILD_DIR,dst=/workspace/artifact/build" \
    --mount "type=bind,src=$HOST_RESULTS_DIR,dst=/workspace/artifact/results" \
    "$IMAGE"
