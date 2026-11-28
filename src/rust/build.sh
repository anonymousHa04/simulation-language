#!/usr/bin/env bash
# Idempotent release build for the Rust entry. Prints build wall time.
#   crate `.`   (zero deps): v1bench, backtest            (V1/V2)
#   crate `v3/` (axum/tokio/serde/...): httpserver, wsserver, jsonbench, dbbench   (V3)
#   crate `v4/` (tonic/axum/async-nats/memmap2): simworker, simclient   (V4; needs protoc)
# Flags: [profile.release] opt-level=3, lto="fat", codegen-units=1 (+ panic="abort" for V1/V2)
#        .cargo/config.toml build.rustflags = -C target-cpu=native (applies to both crates)
# NOTE: an exported RUSTFLAGS env var would override .cargo/config.toml, so we unset it.
set -euo pipefail
cd "$(dirname "$0")"
unset RUSTFLAGS
now() { python3 -c 'import time; print(time.time())'; }
start=$(now)
cargo build --release
t1=$(now)
cargo build --release --manifest-path v3/Cargo.toml
t2=$(now)
cargo build --release --manifest-path v4/Cargo.toml
end=$(now)
mkdir -p bin
cp -f target/release/v1bench target/release/backtest bin/
cp -f v3/target/release/httpserver v3/target/release/wsserver v3/target/release/jsonbench v3/target/release/dbbench bin/
cp -f v4/target/release/simworker v4/target/release/simclient bin/
python3 -c "print('rust build wall time: %.2f s (v1/v2 %.2f s, v3 %.2f s, v4 %.2f s)' % ($end - $start, $t1 - $start, $t2 - $t1, $end - $t2))"
