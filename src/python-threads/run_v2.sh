#!/bin/sh
# Normal (GIL) CPython 3.15, V2 with threads instead of processes: the GIL experiment.
exec /opt/homebrew/bin/python3.15 "$(dirname "$0")/../python/backtest.py" --mode threads --lang python-threads "$@"
