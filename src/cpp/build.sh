#!/usr/bin/env bash
# Idempotent release build for the C++ entry. Outputs go to bin/:
#   V1/V2: v1bench, backtest                         (C++20, stdlib only)
#   V3:    httpserver, wsserver, jsonbench,           (C++23: glaze 9 requires it)
#          jsonbench_nlohmann, dbbench
#   V4:    simworker (gRPC + protobuf from proto/bench.proto, nats.c); httpserver also serves POST /jobs
set -euo pipefail
cd "$(dirname "$0")"
CXX="${CXX:-clang++}"
BREW="${HOMEBREW_PREFIX:-$(brew --prefix 2>/dev/null || echo /opt/homebrew)}"
COMMON=(-O3 -mcpu=native -ffp-contract=off -Wall -Wextra)
CXX20=(-std=c++20 "${COMMON[@]}")
CXX23=(-std=c++23 "${COMMON[@]}" -I"$BREW/include")
PQ=(-I"$BREW/opt/libpq/include" -L"$BREW/lib" -L"$BREW/opt/libpq/lib" -lpqxx -lpq -lhiredis -lnats)
mkdir -p bin gen
protoc -I../../proto --cpp_out=gen --grpc_out=gen --plugin=protoc-gen-grpc="$(command -v grpc_cpp_plugin)" ../../proto/bench.proto
GRPC=($(pkg-config --cflags --libs grpc++ protobuf) -L"$BREW/lib" -lnats)
start=$(python3 -c 'import time; print(time.time_ns())')
pids=()
build() { "$CXX" "$@" & pids+=($!); }
build "${CXX20[@]}" -o bin/v1bench v1bench.cpp alloc_counter.cpp
build "${CXX20[@]}" -pthread -o bin/backtest backtest.cpp
build "${CXX23[@]}" -pthread -o bin/httpserver httpserver.cpp
build "${CXX23[@]}" -pthread -o bin/wsserver wsserver.cpp
build "${CXX23[@]}" -o bin/jsonbench jsonbench.cpp alloc_counter.cpp
build "${CXX23[@]}" -DJSON_NLOHMANN -o bin/jsonbench_nlohmann jsonbench.cpp alloc_counter.cpp
build "${CXX23[@]}" -pthread -o bin/dbbench dbbench.cpp "${PQ[@]}"
build "${CXX23[@]}" -pthread -o bin/simworker simworker.cpp gen/bench.pb.cc gen/bench.grpc.pb.cc "${GRPC[@]}"
fail=0
for p in "${pids[@]}"; do wait "$p" || fail=1; done
end=$(python3 -c 'import time; print(time.time_ns())')
[ "$fail" = 0 ] || { echo "build FAILED" >&2; exit 1; }
"$CXX" --version | head -n1
echo "flags: ${COMMON[*]} (-std=c++20 for V1/V2, -std=c++23 for V3)"
echo "build wall time: $(( (end - start) / 1000000 )) ms (8 targets in parallel; protoc codegen before the timer)"
