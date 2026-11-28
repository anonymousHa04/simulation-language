#!/usr/bin/env bash
exec node "$(dirname "$0")/dist/backtest.js" "$@"
