#!/usr/bin/env bash
exec "$(dirname "$0")/bin/jsonbench" --lib goccy "$@"
