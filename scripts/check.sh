#!/usr/bin/env bash
set -euo pipefail

PRESETS=("asan-ubsan" "tsan" "release")
if [[ $# -gt 0 ]]; then
    PRESETS=("$@")
fi

for preset in "${PRESETS[@]}"; do
    echo "=== Configuring preset: ${preset} ==="
    cmake --preset "${preset}"
    echo "=== Building preset: ${preset} ==="
    cmake --build --preset "${preset}"
    echo "=== Testing preset: ${preset} ==="
    ctest --preset "${preset}" --output-on-failure
done

echo "=== All requested presets passed ==="
