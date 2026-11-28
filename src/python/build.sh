#!/bin/sh
# Idempotent "build" for the Python entry: venv with NumPy (python-numpy) and the V3 stack
# (FastAPI/uvicorn/uvloop/httptools/orjson/pydantic, websockets, msgspec, psycopg3+pool, redis, nats-py),
# plus byte-compilation of all modules. Also ensures the free-threaded 3.15t (python-ft) is installed.
# Prints the wall time.
set -e
cd "$(dirname "$0")"
PY=/opt/homebrew/bin/python3.15
t0=$($PY -c 'import time; print(time.perf_counter_ns())')
if [ ! -x .venv/bin/python ]; then
    uv venv --python "$PY" .venv
fi
uv pip install --quiet --python .venv/bin/python numpy fastapi 'uvicorn[standard]' uvloop httptools orjson \
    pydantic websockets msgspec 'psycopg[binary]' psycopg_pool redis nats-py \
    aiohttp grpcio protobuf
uv python install --quiet 3.15t || echo 'warning: free-threaded 3.15t not installed (python-ft entry unavailable)'
$PY -m compileall -q -j 0 common.py backtest_core.py backtest.py v1bench.py
.venv/bin/python -m compileall -q -j 0 backtest_numpy.py v1bench_numpy.py httpserver.py wsserver.py jsonbench.py dbbench.py \
    jobs.py controlplane.py research_bench.py check_jobs.py
sh ffi/cpp/build.sh
t1=$($PY -c 'import time; print(time.perf_counter_ns())')
$PY -c "import sys; print('python build: %.3f s' % (($t1 - $t0) / 1e9))"
$PY -VV
.venv/bin/python -c 'import numpy; print("numpy", numpy.__version__)'
