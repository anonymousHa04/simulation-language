#!/bin/sh
exec "$(cd "$(dirname "$0")" && pwd)/bin/v1bench" "$@"
