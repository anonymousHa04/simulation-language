#!/usr/bin/env bash
cd "$(dirname "$0")" && exec node dist/controlplane.js "$@"
