#!/bin/sh
# Free-threaded CPython (Python 3.15.0rc1), GIL forced off; V2 in threads mode.
export PYTHON_GIL=0
exec "${PYTHON_FT:-$(uv python find 3.15t)}" "$(dirname "$0")/../python/backtest.py" --mode threads --lang python-ft "$@"
