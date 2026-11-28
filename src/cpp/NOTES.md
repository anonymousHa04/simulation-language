# C++ implementation notes

## Toolchain
- Apple clang version 21.0.0 (clang-2100.1.1.101), target arm64-apple-darwin25.6.0, libc++.
- Standard library only. No third-party libraries.

## Build
`./build.sh` (idempotent; prints compiler version, flags and build wall time). It writes `bin/v1bench` and `bin/backtest`.

```
clang++ -std=c++20 -O3 -mcpu=native -ffp-contract=off -Wall -Wextra -o bin/v1bench v1bench.cpp alloc_counter.cpp
clang++ -std=c++20 -O3 -mcpu=native -ffp-contract=off -Wall -Wextra -pthread -o bin/backtest backtest.cpp
```
- `-ffp-contract=off` turns off FMA contraction, as SPEC §0 requires. `-ffast-math` is never used.
- `-mcpu=native` means the binaries are tuned for the build host and are not portable.
- `CXX` can be overridden from the environment.

`run_v1.sh` and `run_v2.sh` are thin `exec` wrappers that find `bin/` via `$(dirname "$0")`.

## Files
- `common.hpp`: xorshift32, `%016x` bit formatting via `std::bit_cast`, FNV-1a, and `steady_clock` ns.
- `backtest_core.hpp`: the datasets (§2.1/2.2), the per-strategy kernel (§2.4) and the aggregate (§2.5). Both programs use it.
- `v1bench.cpp`: the V1 workloads and driver.
- `backtest.cpp`: the V2 program.
- `alloc_counter.cpp`: replaces the global operator new/delete (linked into `v1bench` only).

## Choices per workload
- **sort_std**: `std::sort` on `std::vector<uint32_t>`. In libc++ this is an introsort (quicksort, falling back to heapsort, with insertion sort for small ranges).
- **hashmap**: `std::unordered_map<uint32_t,uint32_t>` with the default `std::hash` (identity for integers in libc++), the default max load factor of 1.0 and no `reserve()`. It is node-based: separate chaining with one heap allocation per inserted node, which is why alloc_count is about equal to size1 plus the rehash bucket arrays. A flat open-addressing map (absl::flat_hash_map, boost::unordered_flat_map, ankerl) would be much faster. The measured entry stays with the stdlib on purpose, as the "idiomatic stdlib" data point.
- Erase uses `m.erase(key)`, whose return value counts as "remove succeeded". Lookup uses a single `find`.
- **merge_sort, binary_search, lcs_dp, bfs**: written exactly as in the spec, using `std::vector` with index loops.
- **matmul**: i-k-j loop over flat row-major arrays, as the spec says. Because contraction is off, clang may vectorise the inner loop with separate mul and add, which gives the same results bit for bit.
- **trading_seq**: runs the shared kernel sequentially on the main thread.
- All u32 arithmetic uses `uint32_t`, so it wraps natively. 64-bit quantities (dsum, the counters) use `int64_t`/`uint64_t`.

## Allocation counting (V1)
`alloc_counter.cpp` replaces every global `operator new`/`new[]` overload (plain, nothrow, aligned) with a version that calls `malloc`/`posix_memalign` and increments two relaxed `std::atomic<uint64_t>` counters (call count and requested bytes). Every `operator delete` variant calls `free`.
- `alloc_count` and `alloc_bytes` are totals over all iterations. Each iteration counts only the span between the two `steady_clock` reads around the workload call. That span includes the few small strings that build the result fields, but not the driver's own JSON output.
- Allocations that libc/libc++ make directly through `malloc` (for example stdio buffers) do not go through operator new, so they are not counted.
- `gc_count` and `gc_pause_ns` are `null` because C++ has no GC.
- `backtest` does not link the counter.

## V2 concurrency
- `--workers 0`: a plain loop on the main thread, with no threads, atomics or latches.
- `--workers W`: W `std::thread`s.
  - Each thread does `ready.count_down()` on a `std::latch(W)` and then waits on a `std::latch go(1)`.
  - `spawn_ns` runs from the first thread construction until `ready.wait()` returns, so it means all workers have started.
  - `compute_ns` runs from `go.count_down()` until every `join()` has returned.
  - Work is handed out dynamically through `std::atomic<long>::fetch_add(1, relaxed)`, one strategy index per call.
  - Each strategy writes its own slot of a pre-sized `std::vector<StratResult>`. `join()` provides the happens-before edge, so no other synchronisation is needed.
- The dataset is generated once on the main thread and shared by const reference. It is a struct of `std::vector`s: open/high/low/close as `double`, volume as `uint32_t`.
- Aggregation always runs in strategy-index order, whichever worker computed a result.
- `--bars` default when omitted: 2,000,000 for `long`, 150,000 for `default`, 5000 for the other datasets. `--strategies` defaults to 48 and `--workers` to 0.

## Deviations
None from SPEC.md. Formatting uses `snprintf` with `%.6f`/`%.9f`. Apple's libc rounds these correctly, and every golden matches.

---------------------------------------------------------------------------
# V3: backend workloads (SPEC §5)

## Libraries (Homebrew, arm64)
| purpose | library | version |
|---|---|---|
| HTTP + WebSocket | Boost.Beast / Boost.Asio (header-only) | Boost 1.92.0 |
| JSON (primary) | glaze | 9.1.0 |
| JSON (secondary entry `cpp-nlohmann`) | nlohmann/json | 3.12.0 |
| PostgreSQL | libpqxx over libpq | libpqxx 8.0.2, libpq 19.0 (server is PG 17) |
| Redis | hiredis | 1.5.1 |
| NATS | nats.c (`cnats`) | 3.15.0 |

To install: `brew install boost glaze nlohmann-json libpqxx hiredis cnats`. The V3 targets build with `-std=c++23`, because glaze 9 requires C++23. They use the same `-O3 -mcpu=native -ffp-contract=off` as V1/V2. `build.sh` compiles all 7 targets in parallel.

Wrappers: `run_http.sh`, `run_ws.sh`, `run_json.sh` (glaze), `run_json_nlohmann.sh` (lang `cpp-nlohmann`) and `run_db.sh`.

## Why Boost.Beast (rather than Drogon or uWebSockets)
- Beast is the de-facto standard low-level HTTP/WS library in C++. It ships with Boost and is used in production by Ripple and many trading shops.
- It gives full control over the threading model and, for WebSockets, over the outbound queue. Strict backpressure in §5.2 needs that: a hard 1024-message per-client cap with drop counting. Drogon does not expose a per-connection send-queue length. uWebSockets exposes `getBufferedAmount()` (bytes, not messages), and its multi-core setup is one app per thread with SO_REUSEPORT, which does not load-balance on macOS.
- The cost is that you write more yourself than with a full framework: routing and query parsing are hand-written, about 100 lines.
- Connections are handled with C++20 coroutines (`asio::awaitable`, `as_tuple(use_awaitable)`), which is the current idiomatic Asio style.

## Threading model (httpserver and wsserver)
- `--threads T` (default `hardware_concurrency()`, 10 on this machine) creates T `io_context`s with concurrency hint 1. Each is run by exactly one thread, so this is one event loop per core and a connection never needs locks.
- A single acceptor runs on loop 0. It accepts each new socket directly onto the next loop, round-robin. This avoids SO_REUSEPORT, whose load balancing is unreliable on macOS.
- TCP_NODELAY is set on every socket.
- HTTP/1.1 keep-alive is honoured through `req.keep_alive()`. Request bodies are limited to 1 MiB.

## httpserver (§5.1, port 8102)
- The dataset (B=10,000) is generated once. `/marketdata` serialises a `std::span` over a prebuilt `BarOut` array with glaze, which writes shortest round-trip doubles.
- Requests are decoded with glaze into typed wire structs:
  - `error_on_missing_keys=true` and unknown keys ignored.
  - `validate_skipped` and `validate_trailing_whitespace` are on, so malformed JSON and trailing garbage give 400.
  - Integer fields are read as `glz::raw_json_view` and must be plain integer literals: `5` is accepted; `5.0`, `5e0`, `"5"` and `true` give 400. This matches `tools/httpref`. Plain glaze would accept `5e0` for an int64.
  - Number fields accept any JSON number.
  - `name` length is counted in code points.
  - `symbol` must be non-empty.
  - For market orders, a `limit_price` that is present is ignored, as in httpref.
- `POST /backtest` runs `bt::run_params` (the same §2.4 kernel as V1/V2) synchronously on the I/O thread.
- Strategies are stored in a `std::mutex` + `unordered_map`. Positions use a separate mutex. Strategy ids and order ids come from `std::atomic` counters.
- Wrong method or unknown path gives 404.
- Results: `scripts/contract_http.py 8102` passed 161/161. A differential test against `tools/httpref` over 51 edge cases showed no differences.
- `POST /jobs` (§6.3): see V4 below.

## wsserver (§5.2, port 8202)
- The port serves plain HTTP: `/ws` with an Upgrade header becomes a Beast websocket (text frames, no permessage-deflate). `GET /stats` returns JSON, and anything else gets 404.
- **Publisher:** one dedicated `std::thread` that sleeps to absolute `steady_clock` deadlines, so the interval does not drift. For each tick it:
  1. takes `ts` from `system_clock` in µs, right before serialising;
  2. serialises once into an immutable `shared_ptr<const std::string>`;
  3. snapshots the client registry under the registry mutex;
  4. calls `offer()` on each client.
- **Backpressure:** each client has a `std::deque` capped at 1024 messages, protected by that client's own mutex (held only for a push or pop). If the queue is full, `dropped++` and the message is skipped for that client only.
  - If the client's writer is idle, `offer` posts a write to the client's `io_context`, so the publisher never touches the socket.
  - At most one `async_write` is in flight per client. The message being written stays in the queue, so it counts toward the cap, until the write completes; then `sent++`.
  - A slow socket only stalls its own queue. In a 12 s, 1 ms-interval test with 1 slow client out of 4, the slow client had 5,075 drops while the fast clients had 0 gaps and a p99 of 143 µs.
- Messages from clients are read and discarded. The read loop also handles ping and close frames.
- `/stats` fields: `clients` is the number of currently registered sessions; `published` is ticks created; `sent` is completed writes; `dropped` is queue-full drops.
- Results: `wsload --check` and `scripts/contract_ws.py 8202` both pass.

## jsonbench (§5.3)
- **Primary: glaze.** It is the modern C++ choice for typed JSON: compile-time reflection over plain aggregate structs (`json_types.hpp`), so there is no hand-written mapping code. It is also among the fastest typed (de)serialisers.
  - Validation is done by the decoder: every member is required (`error_on_missing_keys`), types are strict (`"qty":"3537"` is a parse error, which is how the stream's bad lines are rejected), unknown keys are ignored, and trailing garbage is rejected. `side` is also checked to be `buy` or `sell`.
  - Doubles are written shortest round-trip.
  - simdjson was not chosen: it parses into a DOM or on-demand view, so the typed mapping and the serialiser would both be hand-written, and it would no longer be one library.
- **Secondary `cpp-nlohmann`** (`bin/jsonbench_nlohmann`, built from the same source with `-DJSON_NLOHMANN`): nlohmann/json is the most widely used C++ JSON library. It parses into a DOM, then strict hand-written `from`/`to` functions run with explicit `is_number_integer` and other type checks; `get<int64_t>()` alone would silently truncate 1.5. It serialises via `to_json(...).dump()`.
- **Timing:**
  - Each parse iteration decodes into a fresh struct, and each serialise iteration writes into a fresh `std::string`, so allocation is included.
  - Loops run for at least 1 s or 200,000 iterations, whichever comes first, checking the clock every 16 iterations. `--test` uses 3 iterations.
  - `parse_mb_s` and `ser_mb_s` both use the input document size.
  - Before timing, a round-trip check (serialise, parse back, compare checksums) runs once per document.
- `alloc_count` and `alloc_bytes` come from the counting `operator new` (`alloc_counter.cpp`) and cover the whole benchmark: parse, serialise and stream loops plus the file loads. `gc_*` fields are null.
- The corpus is found relative to the binary (`bin/../../../expected/json`) or via `--root DIR`.
- Results: all 4 document checksums and the stream (lines, count, rejected, sum_qty, vwap) equal `expected/json/checksums.json` for both builds.

## dbbench (§5.4)
- The design mirrors `src/python/dbbench.py`: the same extra fields (`batches`, `batch_p50_us`, `found`, `rows`, `get_hits`, `received`, `clients`), the extra `pg_copy` phase, and the same percentile rule (nearest rank on index `round(p/100*(n-1))`). It also takes `--tag` and `--only`.
- **PostgreSQL:**
  - Server-side prepared statements (`conn.prepare` plus `tx.exec(pqxx::prepped{...}, pqxx::params{...})`).
  - Autocommit through `pqxx::nontransaction`.
  - The batch phase uses one prepared 4,000-parameter multi-row INSERT per 1,000 rows.
  - `pg_copy` uses `pqxx::stream_to` (text COPY) into a side table, which is then dropped. libpqxx requires a transaction for COPY.
- **pg_concurrent:** 16 `std::thread`s share a hand-written fixed pool of 16 connections (mutex + condition_variable). A connection is checked out for each op. libpqxx has no pool of its own.
- **Redis:** redis-plus-plus is not packaged in Homebrew, so hiredis (the official C client, which redis-plus-plus wraps) is used directly, with synchronous `redisCommand`. Pipelining uses `redisAppendCommand` ×100 followed by `redisGetReply` ×100.
- **NATS (nats.c):**
  - The subscriber's pending limits are set to unlimited, so it never becomes a "slow consumer". The publisher's I/O buffer is 1 MiB. Timing runs from the first publish until the subscriber callback has counted all 500,000.
  - For request/reply, the responder runs on its own connection in the same process, and the requester calls `natsConnection_Request` with a 5 s timeout.
- **Verify:** after phase 2, `{"count":210000,"sum_qty":115305000,"ok":true,"expected_sum_qty":115305000}` was checked and is correct.
- Nothing is blocked: every phase runs.

---------------------------------------------------------------------------
# V4: hybrid architectures (SPEC §6)

## Build
`./build.sh` also runs `protoc` (+ `grpc_cpp_plugin`) on `proto/bench.proto` into `gen/` and builds
`bin/simworker` against Homebrew gRPC 1.85 / protobuf 36 (`pkg-config grpc++ protobuf`) and nats.c.
Kernel: `backtest_core.hpp` gained `run_params_raw` / `run_strategy_raw` over raw pointers;
`run_params` now delegates to it (same arithmetic; V1/V2 `verify.py ... full` and the Python ctypes FFI
goldens all still pass). `v4_common.hpp`: a bars view, a once-per-(dataset, bars) dataset cache, run_range.

## `POST /jobs` on httpserver (§6.3, Architecture A)
- Run: `bin/httpserver --port 8102 --threads T --pool N` (`--pool` default = hardware_concurrency).
- Tasks of `chunk` strategies are posted to a persistent `asio::thread_pool(N)`; the connection's
  coroutine waits on a timer that the last task cancels (posted to the single-threaded loop, so it can
  not race the wait). The dataset is generated once per (dataset, bars) inside the first task.
  ship_data is accepted but irrelevant in-process.
- Validation as in httpref/TypeScript: strict integer literals (strategies 1..1e6, bars 1..5e6, chunk >= 1),
  known dataset names, ship_data a bool; else 400.

## simworker (§6.1)
- `bin/simworker --transport grpc|http-json|nats|uds (--listen 127.0.0.1:P | --socket PATH [--shm FILE] |
  --nats URL) [--threads T]`; prints `READY <addr>`.
- `--threads T` = concurrent jobs. grpc: sync gRPC server, each Run takes a `counting_semaphore(T)` slot.
  http-json / uds / nats: jobs run on an `asio::thread_pool(T)`; I/O on separate Asio loops
  (hardware_concurrency/2) or nats.c's threads. Echo never waits for a job slot.
- Data: ship_data=true reads the protobuf repeated fields in place (no copy; JSON arrays are converted,
  `null` = NaN). `--shm FILE` (uds only) is mmapped once at startup, like the Rust worker: the file must
  exist before the worker starts, and jobs use its first `bars` bars whatever `dataset` says. Otherwise
  each (dataset, bars) is generated once and cached.
- UDS: frames are processed concurrently and answered in request order; errors are type-255 frames with
  the message. NATS: queue group `workers`, errors = empty reply with a `Sim-Error` header. Both as in Rust.

## Verification (correctness only, no timed runs)
- httpserver `/jobs`: `../python/check_jobs.py 8102 --heavy` 285/285; `contract_http.py 8102` 161/161.
- simworker through the Python control plane, `check_jobs.py --heavy`: grpc (2 workers), http-json, uds
  285/285; nats 283/285 (ship_data at B=150000 is 4.2 MB, over the running NATS server's 1 MB max_payload;
  services.sh now asks for 8MB, unverified until NATS is restarted).
  TypeScript control plane over grpc+uds+http+nats C++ workers at once: 269/269.
- uds + `--shm` (file written by Python): default S48 B5000, S48 B150000, S480 B150000 match the goldens;
  the Rust worker gives the same result on the same file. A job with more bars than the file -> error frame.
- Echo of 64 B / 4 KB / 1 MB over grpc and uds (and nats up to 4 KB) returns the same bytes; an unknown
  UDS frame type gets a 255 frame.
- `kill -9` of one of 2 C++ workers during an S=9600 B=150000 job (grpc, uds, http; Python and TS
  control planes): same aggregate as without the kill and as with Rust workers, retries 3-5.
- One unexplained transient: the very first check run right after starting the workers saw connection
  refused / socket-not-found / no-responders on every transport at once while the workers stayed alive;
  it never reproduced in 4 later full runs. Possibly another agent's cleanup of /tmp or ports; not chased.
