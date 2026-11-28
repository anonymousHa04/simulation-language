#!/bin/sh
exec "$(dirname "$0")/.venv/bin/python" "$(dirname "$0")/v1bench_numpy.py" "$@"
