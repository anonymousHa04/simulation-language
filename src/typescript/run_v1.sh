#!/usr/bin/env bash
exec node "$(dirname "$0")/dist/v1bench.js" "$@"
