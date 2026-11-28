#!/bin/sh
# Free-threaded CPython (Python 3.15.0rc1) running the single-threaded V1 reference.
export PYTHON_GIL=0
exec "${PYTHON_FT:-$(uv python find 3.15t)}" "$(dirname "$0")/../python/v1bench.py" "$@"
