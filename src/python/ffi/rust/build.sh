#!/bin/sh
# Builds tlb_rust.so (PyO3) for src/python/.venv's interpreter; plain cargo, no maturin needed.
set -e
cd "$(dirname "$0")"
unset RUSTFLAGS  # would override .cargo/config.toml
PYO3_PYTHON="$(cd ../.. && pwd)/.venv/bin/python" cargo build --release
cp target/release/libtlb_rust.dylib tlb_rust.so
