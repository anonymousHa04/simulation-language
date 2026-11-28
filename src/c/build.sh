#!/usr/bin/env bash
# Release build of the C implementation. Idempotent; prints the build wall time.
set -euo pipefail
cd "$(dirname "$0")"

CC="${CC:-clang}"
CFLAGS=(-std=c11 -O3 -mcpu=native -ffp-contract=off -Wall -Wextra -Wpedantic)
mkdir -p bin

start=$(perl -MTime::HiRes=time -e 'printf "%d", time()*1e9')
"$CC" "${CFLAGS[@]}" -o bin/v1bench v1bench.c backtest_core.c common.c -lm
"$CC" "${CFLAGS[@]}" -pthread -o bin/backtest backtest.c backtest_core.c common.c -lm
# V3: picohttpparser (vendored), yyjson, libpq, hiredis, cnats from Homebrew.
B=/opt/homebrew/opt; HB=/opt/homebrew
NET=(-pthread -I"$HB/include" -L"$HB/lib")
PICO=vendor/picohttpparser/picohttpparser.c
"$CC" "${CFLAGS[@]}" "${NET[@]}" -o bin/httpserver httpserver.c backtest_core.c common.c $PICO -lyyjson -lm
"$CC" "${CFLAGS[@]}" "${NET[@]}" -o bin/wsserver wsserver.c backtest_core.c common.c -lwebsockets -lyyjson -lm
"$CC" "${CFLAGS[@]}" "${NET[@]}" -o bin/jsonbench jsonbench.c common.c -lyyjson -lm
"$CC" "${CFLAGS[@]}" -pthread -I$B/libpq/include -I$B/hiredis/include -I$B/cnats/include -o bin/dbbench \
  dbbench.c backtest_core.c common.c -L$B/libpq/lib -L$B/hiredis/lib -L$B/cnats/lib -lpq -lhiredis -lnats -lm
end=$(perl -MTime::HiRes=time -e 'printf "%d", time()*1e9')

echo "build_wall_ms=$(( (end - start) / 1000000 ))"
