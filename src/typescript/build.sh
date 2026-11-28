#!/usr/bin/env bash
# Idempotent release build: tsc compiles src/*.ts -> dist/*.js (ES2023, ESM).
# Prints the TypeScript compile wall time separately (required metric).
set -euo pipefail
cd "$(dirname "$0")"

# timed <label> <cmd...>: runs cmd and prints its wall time in ms (perf_counter in one process).
timed() {
  python3 -c '
import subprocess, sys, time
label = sys.argv[1]
t0 = time.perf_counter_ns()
rc = subprocess.run(sys.argv[2:]).returncode
dt = time.perf_counter_ns() - t0
print("%s: %.1f ms" % (label, dt / 1e6))
sys.exit(rc)
' "$@"
}

if [ ! -x node_modules/.bin/tsc ]; then
  timed "npm ci (dependency install, not part of compile time)" npm ci --no-audit --no-fund --silent
fi
rm -rf dist
echo "toolchain: tsc $(./node_modules/.bin/tsc --version | awk '{print $2}'), node $(node --version)"
timed "TypeScript compile time (tsc -p tsconfig.json)" ./node_modules/.bin/tsc -p tsconfig.json
echo "outputs: dist/{v1bench,backtest,httpserver,wsserver,jsonbench,dbbench,controlplane,mockworker}.js"

# Comparison metric only: the classic JS-implemented compiler (TypeScript 5.9.3) on the same project.
# It is installed once into .tsc5/ (untimed) and its binary is invoked directly, so npx resolution
# overhead is not counted. Its output goes to .tsc5-out/ and is never run; runtime always uses the
# tsc 7 output in dist/. Set SKIP_TSC5=1 to skip.
if [ "${SKIP_TSC5:-0}" != "1" ]; then
  if [ ! -x .tsc5/node_modules/.bin/tsc ]; then
    npm install --prefix .tsc5 --no-save --no-audit --no-fund --silent typescript@5.9.3 >/dev/null 2>&1 || true
  fi
  if [ -x .tsc5/node_modules/.bin/tsc ]; then
    rm -rf .tsc5-out
    timed "TypeScript $(.tsc5/node_modules/.bin/tsc --version | awk '{print $2}') (JS compiler, comparison only) compile time" \
      .tsc5/node_modules/.bin/tsc -p tsconfig.json --outDir .tsc5-out
  else
    echo "TypeScript 5.9.3 comparison skipped (could not install typescript@5.9.3 into .tsc5/)"
  fi
fi
