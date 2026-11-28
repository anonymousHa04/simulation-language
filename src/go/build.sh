#!/usr/bin/env bash
# Release build: default go build flags plus -trimpath. Outputs to src/go/bin/.
# GOTOOLCHAIN=local pins the installed toolchain (go.mod says go 1.25.0) so no newer toolchain is auto-downloaded.
set -euo pipefail
cd "$(dirname "$0")"
export GOTOOLCHAIN=local
mkdir -p bin
start=$(python3 -c 'import time; print(time.time_ns())')
for cmd in v1bench backtest httpserver wsserver jsonbench dbbench simworker controlplane recoverytest; do
  go build -trimpath -o "bin/$cmd" "./cmd/$cmd"
done
end=$(python3 -c 'import time; print(time.time_ns())')
echo "go build wall time: $(( (end - start) / 1000000 )) ms ($(go version))"
