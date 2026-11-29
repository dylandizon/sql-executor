#!/usr/bin/env bash
set -euo pipefail

PRESET="release"
DATA_DIR=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --preset)
            PRESET="$2"
            shift 2
            ;;
        --data-dir)
            DATA_DIR="$2"
            shift 2
            ;;
        *)
            echo "Usage: $0 [--preset release] [--data-dir <tpch_tbl_dir>]"
            exit 1
            ;;
    esac
done

if [[ "$(uname -s)" != "Linux" ]]; then
    echo "Skipping perf_tpch.sh: perf stat is only supported on Linux."
    exit 0
fi

if ! command -v perf >/dev/null 2>&1; then
    echo "Skipping perf_tpch.sh: 'perf' binary not found."
    exit 0
fi

if ! perf stat -e cycles,instructions -- true >/dev/null 2>&1; then
    echo "Skipping perf_tpch.sh: hardware perf counters unavailable in this kernel/container."
    exit 0
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${REPO_ROOT}/build-${PRESET}"

EVENTS="cycles,instructions,L1-dcache-loads,L1-dcache-load-misses,LLC-loads,LLC-load-misses,branches,branch-misses"

if [[ -n "${DATA_DIR}" ]]; then
    BIN="${BUILD_DIR}/vec-sql"
    if [[ ! -x "${BIN}" ]]; then
        echo "Error: ${BIN} not found. Build preset '${PRESET}' first." >&2
        exit 1
    fi
    echo "=== Running perf stat on vec-sql (.benchmark tpch) ==="
    perf stat -e "${EVENTS}" -- "${BIN}" --load "${DATA_DIR}" -c ".benchmark tpch"
else
    BIN="${BUILD_DIR}/bench/vec_benchmarks"
    if [[ ! -x "${BIN}" ]]; then
        echo "Error: ${BIN} not found. Build preset '${PRESET}' first." >&2
        exit 1
    fi
    echo "=== Running perf stat on vec_benchmarks (BM_TpchQuery) ==="
    perf stat -e "${EVENTS}" -- "${BIN}" --benchmark_filter="BM_TpchQuery" --benchmark_min_time=0.1s
fi
