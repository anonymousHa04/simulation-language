#!/bin/sh
exec "$(dirname "$0")/../python/run_json.sh" --impl msgspec "$@"
