#!/bin/sh
# Builds libtlbcpp.dylib (ctypes shim over src/cpp/backtest_core.hpp).
set -e
cd "$(dirname "$0")"
CPP=../../../cpp
clang++ -std=c++20 -O3 -mcpu=native -ffp-contract=off -fno-fast-math -shared -fPIC \
    -I"$CPP" -o libtlbcpp.dylib tlbcpp.cpp
