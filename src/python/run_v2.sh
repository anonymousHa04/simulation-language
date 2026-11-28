#!/bin/sh
exec /opt/homebrew/bin/python3.15 "$(dirname "$0")/backtest.py" "$@"
