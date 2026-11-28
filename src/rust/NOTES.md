# Rust implementation notes

## Toolchain
* `rustc 1.100.0 (0ef1bc386 2026-11-09) (Homebrew)`, `cargo 1.100.0`, edition 2021.
* Zero external dependencies (std only). No serde: JSON is printed with `format!`.

## Build
`./build.sh` runs `cargo build --release`, copies `target/release/{v1bench,backtest}` to `bin/`
and prints the wall time. It unsets `RUSTFLAGS`, because an exported `RUSTFLAGS` would override
`.cargo/config.toml`.

* `Cargo.toml` `[profile.release]`: `opt-level=3`, `lto="fat"`, `codegen-units=1`, `panic="abort"`.
* `.cargo/config.toml`: `rustflags = ["-C", "target-cpu=native"]`.
* Rust never contracts `a*b+c` into an FMA unless you call `mul_add`, so the §0 "no FMA" rule holds
  without extra flags. `f64::sqrt` is correctly rounded. `{:.6}`/`{:.9}` formatting is exact and
  correctly rounded, and it matches C printf and Python `%`.

## Layout
* `src/lib.rs`: xorshift32, `bits()`, FNV-1a, the counting allocator, datasets (§2.1/§2.2), the §2.4
  kernel (`run_strategy` works on borrowed `&[f64]`/`&[u32]` slices) and the §2.5 aggregate.
* `src/bin/v1bench.rs`: the V1 workloads. `src/bin/backtest.rs`: the V2 program.

## V1 choices
* All u32 math uses `wrapping_*` ops (or `u32` shifts/xor, which cannot overflow).
* `sort_std`: `slice::sort_unstable` (ipnsort, a pattern-defeating introsort-style quicksort).
* `hashmap`: `std::collections::HashMap<u32,u32>` with the **default SipHash-1-3 hasher**
  (`RandomState`), as in idiomatic Rust. That hasher is DoS-resistant but slow for small integer
  keys. FxHash or ahash (third-party crates) would be noticeably faster, and so would an
  identity/multiplicative hasher. No `hashmap_fx` variant is included because it would need a
  dependency or a hand-written hasher.
* Workload sizes go through `std::hint::black_box`, and so does each result, so LLVM cannot
  constant-fold a workload or hoist it out of the `--iters` loop.
* `matmul` uses the i-k-j loop with `zip` over row slices, so it has no bounds checks. LLVM
  vectorizes it, which is allowed because every lane keeps the spec's per-element operation order.
* `lcs_dp` uses `u32` rows. The values are at most L, so it is equivalent to `int`.
* `bfs`: `dist` is `i32`, `dsum` is `i64`, and CSR offsets are `u32` (E fits).
* Each `--iters` iteration rebuilds every allocation and all data from scratch, inside the timed
  region.

## Allocation counting
`v1bench` installs `#[global_allocator] static GLOBAL: CountingAlloc` (`lib.rs`), which wraps
`System`. Each `alloc`, `alloc_zeroed` and `realloc` adds 1 to `alloc_count` and the requested size
(the new size for `realloc`) to `alloc_bytes`, using two relaxed atomic adds. The output fields are
totals across all iterations, measured only around the timed workload calls. `gc_count` and
`gc_pause_ns` are `null` because there is no GC. `backtest` does not install the counting allocator.

## V2 (`backtest`)
* The dataset is generated once (`gen_ns`). Workers borrow `&[f64]`/`&[u32]` slices of it
  read-only, with no copying and no `Arc`.
* `--workers 0`: a plain loop in the main thread with no threads, atomics or barrier.
  `spawn_ns = 0`.
* `--workers W`: `std::thread::scope` with W scoped threads and a shared `AtomicUsize` counter
  (`fetch_add(1, Relaxed)`), which hands out one strategy index at a time.
  * `spawn_ns`: from before the first `spawn` until a `Barrier(W+1)` releases. That is the point
    where every worker is running and waiting, and the main thread has arrived.
  * `compute_ns`: from the barrier release until every worker has been `join`ed and its results
    placed, by strategy index, into a `Vec<Option<StratResult>>`.
  * Each worker collects results into a thread-local `Vec`, which avoids false sharing on a shared
    output array, and returns it through `join`.
* The aggregate always sums in strategy-index order, so the output does not depend on W.
* Default `--bars` when it is omitted: `default` 150000, `long` 2000000, every other dataset 5000.
  The default `--strategies` is 48, `--workers` is 0 and `--dataset` is `default`.
* No Rayon. `std::thread` is the only mechanism.

## Deviations (V1/V2)
None from SPEC.md. Every V1 test and full golden and every V2 quick and full golden match bit for bit.

---------------------------------------------------------------------------

# V3 (SPEC §5): crate `v3/`

V3 lives in a separate crate (`v3/Cargo.toml`) so the V1/V2 crate stays dependency-free. It
depends on `tlb` (the parent crate) by path for the dataset and kernel. It uses the same release
profile (opt-level 3, fat LTO, 1 CGU) and `-C target-cpu=native`, but keeps **panic = unwind**,
so a bug in one handler cannot abort a whole server. `build.sh` builds both crates and copies
everything into `bin/`. The wrappers are `run_http.sh`, `run_ws.sh`, `run_json.sh` and `run_db.sh`.

Resolved crate versions (`v3/Cargo.lock`): axum 0.8.9 (features: http1, tokio, query, ws; hyper 1
underneath), tokio 1.54.1, serde 1.0.229, serde_json 1.0.154 (feature `float_roundtrip`),
futures-util 0.3.34, bytes 1.12.2, tokio-postgres 0.7.18, deadpool-postgres 0.14.2, redis 1.8.3
(tokio-comp, aio), async-nats 0.53.0.

## httpserver (port 8103)
* axum 0.8 on a tokio **multi-thread runtime with `worker_threads = --threads`** (default = all
  logical cores). One process, a work-stealing scheduler, one listener on 127.0.0.1 and
  TCP_NODELAY on every accepted socket. HTTP/1.1 keep-alive is hyper's default. Nothing is logged
  per request.
* State is an `Arc<App>`: the dataset (B=10,000, read-only), `Mutex<HashMap>` for strategies and
  positions, and `AtomicU64` id counters (ids start at 1).
* Validation is type-checked serde deserialization into `#[derive(Deserialize)]` structs. The
  body is read as raw `Bytes`, so a missing or odd Content-Type still gives our 400 JSON error and
  not axum's 415. An integer field rejects `5.5`, `"5"`, `true` and `null`. `side` and `type` are
  enums. Trailing garbage is rejected. A top-level non-object is rejected explicitly, because
  serde's derived visitor would also accept a JSON array. Range checks are done by hand. Unknown
  fields are ignored.
* **`/backtest` runs the §2.4 kernel inline in the async handler (no `spawn_blocking`).** At most
  10,000 bars is roughly 10–40 µs of CPU. That is about the cost of a `spawn_blocking` round trip
  (a hand-off to the blocking pool, a wake-up and a hand-back), and it is under the usual
  ~100 µs guideline for blocking inside a tokio task. Inline is faster and is what a production
  axum service would do for work this small.
* Ambiguity choices:
  * `name` length is counted in Unicode scalar values (chars), 1..=64.
  * A missing or empty `symbol` on `/marketdata` returns 400.
  * A `limit_price` on a `market` order is ignored (SPEC §5.1 pin). `limit_price: null` counts as
    absent, so a limit order with a null price returns 400.
  * `symbol` on `/orders` must be non-empty.
  * A wrong method or an unknown path returns 404 with `{"error":"not found"}` (via
    `method_not_allowed_fallback`).
* Doubles are serialized by serde_json/ryu: shortest round-trip text.
* `POST /jobs` (§6.3, V4): see the V4 section below.

## wsserver (port 8203)
* axum 0.8 `ws` (tokio-tungstenite underneath). Text frames, no permessage-deflate. `GET /stats`
  is on the same port. The runtime is configured as for httpserver (`--threads`).
* A single publisher task uses `tokio::time::interval(--interval-ms)` with the default Burst
  missed-tick behaviour, so the seq rate follows wall time. Once per tick it reads `ts`
  (SystemTime, µs), serializes the tick once with serde_json into an `Utf8Bytes` (Arc-backed, so a
  clone is a refcount bump), and calls `try_send` on each client's **bounded mpsc (1024)**.
  `Full` increments `dropped` for that client only. The publisher never awaits a client. The
  client registry is a `Mutex<HashMap<id, Sender>>`, held only for the non-blocking `try_send`
  loop. The publisher ticks even with zero clients.
* Each client has a writer task that takes up to 64 queued messages (`recv_many`), `feed`s them
  and `flush`es once. The reader loop ignores inbound data and ends on Close or error, then
  unregisters the client and aborts the writer.
* `/stats`:
  * `clients` = currently registered clients.
  * `published` = ticks created.
  * `sent` = frames actually flushed to client sockets.
  * `dropped` = queue-full drops.

## jsonbench
* serde derive structs for Tick, BookSnapshot, BarSeries and Portfolio, with owned `String`s (the
  idiomatic default; borrowed `&str` would be faster). Every field is required and type-checked.
  `side` is an enum. Unknown fields are ignored. Stream lines whose `qty` is a string fail
  deserialization and are counted as `rejected`.
* serde_json's **`float_roundtrip`** feature is enabled. The default float parser is not
  guaranteed to be correctly rounded, and the checksums need exact doubles. This costs some parse
  speed and is the honest setting.
* Loop: each op is repeated until >= 1 s or 200,000 iterations (`--test`: 3). The clock is read
  every 16 iterations. Serialization uses `to_writer` into a reused `Vec`. After the loop, an
  untimed check confirms that the serialized text parses back to the same checksum.
* `parse_mb_s` and `ser_mb_s` both use the input document size (`bytes`), with MB = 1e6 bytes.
  The extra fields `parse_iters` and `ser_iters` are reported.
* `alloc_count` and `alloc_bytes` come from the counting `#[global_allocator]`. They cover all
  benchmark phases after the files are loaded.
* The corpus is found by walking up from the executable to `expected/json`, or set with
  `--corpus DIR`.

## dbbench
* PostgreSQL uses tokio-postgres with `NoTls`. Phases 1–4 use one pooled connection with
  `prepare`d statements.
  * The batch insert is one prepared 1,000-row × 4-parameter INSERT.
  * `pg_concurrent` is 16 tokio tasks over a deadpool pool of 16 (`RecyclingMethod::Fast`). Each op
    does `pool.get()` plus `prepare_cached`. A point read on client c, op k, uses id
    `1 + ((c*2000+k)*7919) % 200000`.
  * The optional `pg_copy` phase is not implemented.
* Redis uses redis-rs 1.x with one multiplexed async connection. The SET/GET value is 100 × "v".
  Pipelined keys are `p:<i>`.
* NATS uses async-nats with separate subscriber and publisher connections. The subscriber
  connection has `subscription_capacity = 2^20`, so the client never drops as a slow consumer, and
  waiting for receipt times out after 60 s. Request/reply uses subject `bench.rpc` and a responder
  on its own connection that echoes the payload (128 B).
* Batched phases (`pg_batch_insert`, `redis_pipeline`) report `ops` as rows/commands and leave
  `p50_us`/`p95_us`/`p99_us` null, because those ops are not individual. Per-batch latency is
  reported separately as `batch_p50_us`/`batch_p99_us`, along with `batches`. Percentiles are
  nearest-rank, in µs.
* `verify` holds `count`, `sum_qty`, `expected_sum_qty` (115305000) and `ok`.
* `--tag T` namespaces the table (`ticks_T`), the Redis keys (`T:`) and the NATS subjects (`.T`),
  so test runs can't collide with other languages. The default is the SPEC names. `--only
  pg,redis,nats` selects groups.

---------------------------------------------------------------------------

# V4 (SPEC §6): crate `v4/`, `POST /jobs` in `v3/`, PyO3 module in `src/python/ffi/rust`

`./build.sh` also builds `v4/` (needs `protoc`; `v4/build.rs` uses `$PROTOC` or
`/opt/homebrew/bin/protoc`, libprotoc 36.2) and copies `simworker` and `simclient` to `bin/`.
Wrapper: `run_simworker.sh`. Resolved versions (`v4/Cargo.lock`): tonic 0.14.9 + prost 0.14.6
(codegen via tonic-prost-build), axum 0.8.9, tokio 1.54.1, async-nats 0.53.0, memmap2 0.9.12,
reqwest 0.13.5 (simclient only), serde_json 1.0.154 (`float_roundtrip`).

## simworker
```
bin/simworker --transport grpc      --listen 127.0.0.1:P         [--threads T] [--io-threads N]
bin/simworker --transport http-json --listen 127.0.0.1:P
bin/simworker --transport nats      --nats nats://127.0.0.1:4222
bin/simworker --transport uds       --socket /tmp/x.sock [--shm /path/dataset.bin]
```
* Prints `READY <addr>` after bind/subscribe. Ends gracefully on SIGTERM/SIGINT (drains in-flight
  jobs for up to 30 s).
* Concurrency: tokio multi-thread runtime for I/O (`--io-threads`, default all cores). Each Run
  takes a permit from `Semaphore(--threads)` (default all cores), then decode + materialize +
  kernel run on `spawn_blocking`, strategies sequentially in that one thread. Echo skips the
  semaphore and is answered on the I/O threads.
* Data by reference: datasets are generated once per (dataset, bars) and cached (`OnceLock` cells,
  so concurrent first requests generate once). Data by value: the shipped arrays are used as is;
  `bars` truncates them (0 = use `close.len()`); arrays shorter than `bars` are an error.
* `decode_ns` = request decode + dataset materialization. For gRPC, tonic decodes protobuf before
  the handler, so there it covers materialization only.
* http-json: `POST /run` and `POST /echo`. JSON field names are the proto snake_case names;
  lowerCamelCase aliases and string-encoded u64 are accepted (proto3 JSON). **NaN quirk:** JSON
  has no NaN, and serde_json/`JSON.stringify` write it as `null`. The `missing` dataset has NaN
  closes, so the bar arrays accept `null`, `"NaN"`, `"Infinity"` and `"-Infinity"` (a direct serde
  visitor, not `untagged`, which would buffer each element). Errors: 400 `{"error":..}`.
* nats: queue group `workers` on `sim.run` / `sim.echo`, protobuf bodies. Errors are replied with
  an empty body and header `Sim-Error: <msg>`.
* uds: `[u32 BE len][u8 type][protobuf]` where len = 1 + payload length. Types 1=Run, 2=Echo, and
  an extension 255=error (UTF-8 message). One connection may pipeline requests; they run
  concurrently (under the semaphore) and are answered in request order. Max frame 1 GiB.
* `--shm FILE` (uds only): the file is mmapped read-only (memmap2) and the kernel reads `&[f64]`/
  `&[u32]` views straight from the mapping (no copy). Requests with `ship_data=false` use it
  regardless of `dataset`; `bars` takes a prefix (0 = all) and more bars than the file holds is an
  error. Header and size are validated on open. macOS limits socket paths to 104 bytes, so use
  short paths like `/tmp/x.sock`.
* `bin/simclient --write-shm FILE [--dataset D] [--bars B]` writes a dataset file in the §6.1 layout.

## simclient (correctness driver, not a benchmark)
`bin/simclient --target grpc://H:P|http://H:P|nats://H:P|uds:///path [--dataset D] [--strategies S]
[--bars B] [--chunk C] [--ship-data]` splits the job, aggregates per §2.5, and compares the
aggregate and every per-strategy bit pattern with `expected/v2/<D>_S<S>_B<B>.json`. It prints one
JSON line with `ok`. `--echo N` checks an N-byte Echo round trip. uds pipelines all frames on one
connection, which also checks reply ordering.

Verified (2026-11-28): every transport passes all 8 B=5000 datasets (chunk 7), default
S48/B150000 (chunk 10), S480/B150000 (chunk 10, four transports concurrently), long B=2,000,000
(http-json), ship_data at B=5000 (including `missing`) and B=150000, Echo with 0 B/64 B/4 KB/1 MB,
shm (default B150000 and B5000 prefix, missing B5000), and the error paths (bad JSON, unknown
dataset, bars=0, bars > shm, `--shm` without uds, truncated shm file).

**BLOCKED (server config, not worker code):** NATS rejects messages above the server's
`max_payload`, which is 1 MiB by default, and `scripts/services.sh` starts nats-server with
defaults. So over NATS, ship_data at B=150000 (a ~4 MB JobRequest) and the 1 MB Echo fail with
"max payload size exceeded". The fix is to start nats-server with `--max_payload 8MB` (or a config
file). Both work over the other transports.

## POST /jobs on httpserver (§6.3)
* Body as in §6.2. Validation matches `src/python/jobs.py`: strategies 1..1e6, bars 1..5e6,
  chunk >= 1, a known dataset, `ship_data` a bool (defaults: dataset "default", ship_data false).
  Fields are type-checked by serde (`4.0`, `true` and `"4"` are rejected).
* The job runs on `spawn_blocking`. Inside it, the V2 mechanism is used: min(`--threads`, tasks)
  scoped `std::thread`s take task indices from a shared `AtomicUsize`. With 1 worker the task runs
  in the blocking thread with no spawn. Threads are spawned per request, as in V2, and there is no
  persistent pool, so concurrent requests each spawn their own threads.
* Data by reference: an in-process (dataset, bars) cache. `ship_data=true`: each task first clones
  the four arrays, which is data by value in-process.
* The reply has the §6.2 fields plus `retries: 0`. `elapsed_ns` covers the request, from body
  decode to aggregation. `worker_compute_ns_sum` sums the per-task kernel times.
* Verified: `src/python/check_jobs.py 18103 --heavy` passes 285/285, and `scripts/contract_http.py`
  still passes 161/161.

## PyO3 module `tlb_rust` (`src/python/ffi/rust`)
* Build: `src/python/ffi/rust/build.sh`, which runs plain `cargo build --release` with
  `PYO3_PYTHON=src/python/.venv/bin/python` (CPython 3.15) and copies `libtlb_rust.dylib` to
  `tlb_rust.so` next to it. maturin is not needed. pyo3 0.30.1. Its `.cargo/config.toml` sets
  `target-cpu=native` plus `-undefined dynamic_lookup`, which macOS needs for extension modules.
* `tlb_rust.run_strategies(high, low, close, volume, start, count)` returns
  `[(s, trades, wins, losses, final_equity, max_dd), ...]`, the same shape as the C++ binding and
  `backtest_core.aggregate`. Inputs are any C-contiguous 1-D buffers (numpy float64 x3, uint32),
  read zero-copy through `PyBuffer`, with dtype/length/contiguity checked. It calls the same
  `tlb::run_strategy`, and the GIL is released (`py.detach`) while the kernel runs.
* Verified: `src/python/.venv/bin/python src/python/ffi/rust/check.py` matches every B=5000 golden
  plus default S48 and S480 at B=150000 (aggregate and per-strategy, compared exactly), and
  rejects wrong-length, wrong-dtype and strided inputs.
