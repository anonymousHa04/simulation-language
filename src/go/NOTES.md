# Go implementation

## Toolchain
- go1.25.5 darwin/arm64 (module `tlbench`, `go 1.25` in go.mod, no third-party dependencies).
- Build: `./build.sh`, which runs `go build -trimpath -o bin/<name> ./cmd/<name>` for every command
  (`v1bench`, `backtest`, `httpserver`, `wsserver`, `jsonbench`, `dbbench`, `simworker`, `controlplane`, `recoverytest`), with `GOTOOLCHAIN=local`.
  Otherwise default flags: no `-gcflags`, no PGO profile, default `GOAMD64`/`GOARM64` level.
- Build wall time is printed. A cold build (empty GOCACHE) takes about 1.7 s; a rebuild that hits the cache takes about 0.1 s.
  To time a cold build, run it with a fresh `GOCACHE`.

## Layout
- `internal/kernel/kernel.go`: xorshift32, FNV-1a, formatting helpers, datasets (§2.1/§2.2), `RunStrategy` (§2.4), aggregate (§2.5).
- `cmd/v1bench/main.go`: the V1 workloads (§1).
- `cmd/backtest/main.go`: the V2 program (§3).
- `run_v1.sh` / `run_v2.sh`: `exec` wrappers that resolve paths from `$(dirname "$0")`.

## Runtime settings
- GC: default (`GOGC=100`, no `GOMEMLIMIT`). The program does not call `debug.SetGCPercent`.
- GOMAXPROCS: default (all logical cores). The program does not set it.
- The `alloc_count`, `alloc_bytes`, `gc_count` and `gc_pause_ns` fields are deltas of `runtime.MemStats`
  (`Mallocs`, `TotalAlloc`, `NumGC`, `PauseTotalNs`), totalled across all iterations. `ReadMemStats` is
  called once before the first iteration and once after the last, so it is not part of the timed region.
- Timing uses `time.Now()` / `time.Since()`, which read Go's monotonic clock.

## Idiomatic choices
- `sort_std` uses `slices.Sort` on `[]uint32` (pattern-defeating quicksort, unstable).
- `hashmap` uses the built-in `map[uint32]uint32`, created with no size hint. Go 1.24+ implements it as a Swiss table.
  Delete is written as `if _, ok := m[k]; ok { delete(m, k) }` because `delete` does not report whether the key was present.
- `merge_sort` copies the leftover runs with the built-in `copy`.
- V2 work distribution uses a shared `atomic.Int64` counter (`Add(1)-1`), not a channel queue. Each goroutine claims
  one strategy index at a time and writes `results[s]`; each slot has exactly one writer, so no lock is needed.
  `spawn_ns` runs from the first `go` statement until all W goroutines have signalled a ready WaitGroup.
  `compute_ns` runs from `close(start)` (the release) until a done WaitGroup completes.
  The dataset is generated once and shared read-only through a pointer.
- `--workers 0` runs the strategies in a plain loop in the main goroutine, with no goroutines or sync primitives.
- `--bars` defaults to 150000 for `default`, 2000000 for `long` and 5000 for every other dataset.

## FMA handling (SPEC §0)
The Go spec allows the compiler to fuse `x*y+z`, even across statements, and the arm64 backend does so.
The spec also guarantees that an explicit `float64(...)` conversion rounds the value. So every float product is
wrapped in `float64(...)`, including products stored in a variable that is later added (`fee`, `cost`,
`proceeds`). `XorShift32.F64` also wraps its result. Without that wrapper, the compiler rewrote `/16777216.0` as a
multiply by 2^-24 and fused it with the caller's `u1 - 0.5` into one FNMSUB. That fusion was harmless because the
scaling is exact, but the wrapper removes it anyway.
Verification: `go tool objdump -s tlbench bin/{v1bench,backtest} | grep -ciE 'FMADD|FMSUB|FNMADD|FNMSUB'`
returns 0 for both binaries, and all goldens match bit for bit.

## Deviations
None from SPEC.md. `max(o,c)` and `min(o,c)` in the dataset generators follow Python's tie behaviour
(the first argument wins unless the second is strictly greater or smaller). This only matters for NaN, which does not occur there.
Double formatting uses `fmt` `%.6f` / `%.9f`, which is correctly rounded like Python's.

## V3 (SPEC §5)

### Dependencies (go.mod; pinned to versions whose go.mod allows go 1.25)
The newest nats.go (1.54+), go-redis (9.23+) and golang.org/x/* releases declare `go 1.26`.
With GOTOOLCHAIN=auto, `go get` would silently download go1.26 and also change the V1/V2 compiler.
So these are pinned to the newest releases that still allow go 1.25, and `build.sh` exports `GOTOOLCHAIN=local`.

| purpose | module | version |
|---|---|---|
| WebSocket | github.com/coder/websocket | v1.8.15 |
| JSON (secondary) | github.com/goccy/go-json | v0.12.0 |
| PostgreSQL | github.com/jackc/pgx/v5 (+ pgxpool) | v5.13.0 |
| Redis | github.com/redis/go-redis/v9 | v9.22.0 |
| NATS | github.com/nats-io/nats.go | v1.53.1 |

### httpserver (port 8104), `run_http.sh`
- Uses stdlib net/http (one goroutine per connection, HTTP/1.1 keep-alive) and encoding/json. `--threads T` calls `runtime.GOMAXPROCS(T)`.
  The default is all logical cores.
- Routing is a single `ServeHTTP` that switches on path and method. Anything else, including a wrong method on a
  known path, returns 404. Go 1.22+ mux patterns would answer a wrong method with 405, which is why they are not used.
- `/marketdata` holds a prebuilt `[]bar` from the B=10000 dataset and calls `json.Marshal` on each request, which gives
  shortest round-trip doubles. Responses carry an explicit Content-Length, so they are not chunked.
- Validation matches tools/httpref:
  - Required fields are pointer fields, so a missing field or `null` gives 400.
  - Wrong JSON types are 400 via encoding/json's type errors: `"5"`, `true`, `5.0` and `5e0` into an int all fail.
  - Name length is counted in code points.
  - `limit_price` is a `json.RawMessage` that is decoded only for limit orders, so a market order ignores it whatever its type.
- Shared state:
  - Strategies are stored in a map behind a `sync.Mutex`, with ids from an `atomic.Int64`.
  - Positions are a `map[string]int64` behind a `sync.Mutex`, and order ids come from an `atomic.Int64`.
- `/backtest` calls `kernel.Simulate` on `[:bars]` subslices of the shared dataset, inside the request goroutine.
- Known quirk: encoding/json matches object keys case-insensitively, so `{"NAME":..}` is accepted as `name`
  (httpref rejects it). This is inherent to encoding/json v1 and left as is.
- `POST /jobs` (§6.3, Architecture A): same body/response as the control plane (`retries` is always 0). It runs through
  `internal/jobs` with a single in-process `sim.Engine` of `--threads` job slots: tasks of `chunk` strategies are
  dispatched to goroutines, at most `--threads` outstanding per job, and the engine semaphore caps all concurrent
  requests at `--threads` running tasks. The dataset is generated once per (dataset, bars) and shared read-only.
  `ship_data` is accepted and ignored (nothing crosses a boundary in-process).

### wsserver (port 8204), `run_ws.sh`
- Uses net/http and coder/websocket with compression disabled. `/ws` and `/stats` are served on the same port.
  `--threads` sets GOMAXPROCS, and `--interval-ms` defaults to 10.
- A single publisher goroutine drives a `time.Ticker`. `ts` is `time.Now().UnixMicro()`, taken right before
  serialization. The message is built once per tick with strconv (`px` uses 'g' with precision -1, i.e. shortest
  round-trip), and the same `[]byte` goes to every client.
- Each client has a `chan []byte` with capacity 1024. The publisher fans out under an `RWMutex` read lock with a
  non-blocking `select`. When a client's queue is full, the message is dropped for that client only and
  `dropped` is incremented (atomic).
- Each client has a writer goroutine. `sent` counts messages whose `conn.Write` succeeded.
- Each client also has a reader goroutine that discards incoming frames. It does not use `CloseRead`,
  which would close the connection when the client sends data.

### jsonbench, `run_json.sh` (lang "go") and `run_json_goccy.sh` (`--lib goccy`, lang "go-goccy")
- Structs are typed. **Presence validation**: encoding/json leaves missing fields at their zero value, so every required
  scalar is a pointer, and every array or object is a slice or pointer. `Validate()` walks the whole tree and
  rejects any nil, which covers both a missing field and JSON `null`. Tags are `[]*string`, so a null tag is caught too.
- Type errors (for example `qty` given as a string in the stream) come from the decoder as UnmarshalTypeError.
  `side` must be "buy" or "sell". `cmd/jsonbench/validate_test.go` checks both libraries (`go test ./cmd/jsonbench`).
- The cost of this design is one allocation per scalar field, which shows up in alloc_count.
  It is the idiomatic encoding/json way to detect presence.
- Timing loop: each phase runs until it reaches 1 s or 200000 iterations, whichever comes first; with `--test` it runs 3 iterations.
  Each parse iteration decodes into a fresh `new(T)` and validates it.
- `parse_mb_s` and `ser_mb_s` both use the input file size, with MB = 1e6 bytes.
- After timing (untimed), the serialized output is re-parsed and must give the same checksum.
- The stream file is loaded into memory first (untimed) and split on `\n`. Each line decodes into a fresh `Tick`.
- The corpus directory is found relative to the binary (`../../../expected/json`), or from `$JSON_CORPUS`.
- goccy/go-json v0.12.0 builds and runs on arm64 and uses the same structs and validation. sonic was not used,
  because it only has a JIT on amd64.

### dbbench, `run_db.sh`
- PostgreSQL:
  - Uses pgx/v5 pgxpool with MaxConns and MinConns set to 16. Sequential phases acquire one pool connection.
  - Statements go through pgx's default statement cache (QueryExecModeCacheStatement), so they are prepared on each connection.
- Phases:
  - **pg_batch_insert:** one 4000-parameter multi-row INSERT per batch of 1000 rows. `ops` counts rows; percentiles are null.
  - **Verification:** `count(*), sum(qty)` is checked against (210000, 115305000), which is computed in code.
    The program exits non-zero if they differ.
  - **pg_concurrent:** each of the 16 goroutines holds its own pool connection. Even op k does a point read of
    id = 1 + ((c*2000+k)*7919) % 200000 (my choice; the spec does not give the id). Odd op k inserts row 300000+c*2000+k.
  - **pg_copy** (extra phase, run after pg_concurrent): `pgx.CopyFrom` of rows 10000..209999 into `<table>_copy`,
    which is dropped afterwards. This keeps the main table's ids and counts as the spec defines them.
- Redis: go-redis with PoolSize 1, sequential.
  - **redis_set_get:** ops = 100000 (SET plus GET), each with its own latency.
  - **redis_pipeline:** 2000 `Pipeline().Exec` calls of 100 SETs each, using the same `k:<i>` keys. Percentiles are null.
- NATS: the subscriber and the publisher use separate connections.
  - **nats_pubsub:** the subscriber's pending limits are disabled (-1), so 64 MB of messages cannot trigger slow-consumer drops.
    Timing runs from the first publish until the 500000th message arrives.
  - **nats_request_reply:** the responder runs on the subscriber connection, on subject `<subject>.rr`, and echoes the 128-byte payload.
- Extra flags: `--table`, `--subject`, `--pg`, `--redis` and `--nats`. They default to the spec's values
  and exist only to isolate test runs.
- The output includes `verify:{count,sum_qty,expected_count,expected_sum_qty,ok}`.

## V4 (SPEC §6)

### Build / run
- `./build.sh` builds `bin/simworker`, `bin/controlplane` and `bin/recoverytest` with the rest. New direct deps:
  google.golang.org/grpc v1.84.0 and google.golang.org/protobuf v1.36.12 (already in go.sum; `internal/benchpb` is
  generated from `proto/bench.proto`).
- Workers (each prints `READY` once bound/subscribed; `--threads` default = logical cores):
  - `bin/simworker --transport grpc --listen 127.0.0.1:50051 --threads 4`
  - `bin/simworker --transport http-json --listen 127.0.0.1:50052 --threads 4`
  - `bin/simworker --transport nats --nats nats://127.0.0.1:4222 --threads 4`
  - `bin/simworker --transport uds --socket /path/w.sock [--shm /path/ds.bin] --threads 4`
- Control plane (prints `READY 8304`):
  `bin/controlplane --port 8304 --workers grpc://127.0.0.1:50051?threads=4,grpc://127.0.0.1:50053?threads=4
  [--inflight K] [--task-timeout-ms 30000] [--worker-threads 4] [--shm /path/ds.bin]`
  then `curl -XPOST localhost:8304/jobs -d '{"strategies":480,"bars":150000,"dataset":"default","chunk":10,"ship_data":false}'`.
  Worker URL schemes: `grpc://`, `http://`, `nats://`, `uds:///path`; `?threads=` as in the TS control plane.
- Failure recovery (§6.5.5): `bin/recoverytest [--transport grpc|http-json|uds] [--strategies 480 --bars 150000 --chunk 10]
  [--threads 4] [--kill-ms 300] [--worker-bin X] [--cp-bin Y]`. It starts 2 workers + a control plane (only PIDs it
  starts are killed), runs a warm-up and a baseline job, then the same job with `kill -9` of worker 0 at `--kill-ms`,
  restarts it at once (supervisor) and prints one JSON line: baseline/failure wall ns, correctness vs
  `expected/v2/default_S<S>_B<B>.json`, retries, `finished_before_kill`, `worker_restart_ready_ns` (exec -> READY).
  `--worker-bin`/`--cp-bin` accept other languages' binaries that take the SPEC flags.

### simworker
- `internal/sim`: `Engine` (T-slot semaphore, per-(dataset, bars) generated-dataset cache, inline data, mmapped
  `--shm` file re-mapped when its inode/size changes), uds framing and the http-json types.
- uds framing: length counts the type byte plus protobuf bytes (SPEC §6.1), same as Rust, C++, TS, Python and tools/boundary.
  Frames on one connection are handled in order; clients use several connections. A job error closes the connection.
- http-json: `POST /run`, `POST /echo` (raw bytes back). uint64 fields are JSON numbers (decimal strings accepted).
  NaN (dataset `missing`, ship_data=true) travels as `null` and decodes back to NaN.
- nats: queue group `workers` on `sim.run` / `sim.echo`; each Run gets its own goroutine (callbacks are serialized),
  the engine caps execution at T. Errors are replied with header `Sim-Error` and an empty body.
- Echo over grpc/nats/uds decodes and re-encodes the `EchoMsg`.
- `decode_ns`: transport decode + dataset materialization. For grpc the protobuf decode happens inside grpc-go before
  the handler, so only materialization is counted.
- `--shm` ignores the request's `dataset` name (the file layout has none): the control plane must write the matching file.
- Bars are capped at 5,000,000 for generated datasets (same bound as POST /jobs).

### controlplane
- `internal/jobs` mirrors the TS control plane's policy: tasks are dispatched in index order with at most `--inflight`
  outstanding; a worker is chosen by least `inflight/threads`, preferring workers the task has not failed on and
  that have not failed in the last 500 ms. A failed task (transport error or `--task-timeout-ms`) is retried up to 3
  times (4 attempts) and the job returns 502 after that. A malformed response (wrong count / s out of range) fails the job.
- grpc client: reconnect backoff 50 ms base, 1 s max (grpc-go's default grows to 120 s, which would keep a restarted
  worker idle during the recovery test).
- http client: keep-alive pool with `MaxIdleConnsPerHost = 4*threads`; with ship_data the JSON arrays are encoded once
  per dataset and reused for every task.
- `--shm`: before a ship_data=false job, writes the (dataset, bars) dataset file (temp + rename); a job needing a
  different dataset waits until no running job uses the current file.
- BLOCKED (environment): ship_data=true over NATS for B=150,000 (4.0 MB request) exceeds the shared NATS server's
  `max_payload` of 1 MB; the control plane fails such tasks with a clear error (502). B=5000 ship_data works.

### V4 verification (correctness only; no timed runs)
- `go test -race ./internal/jobs` (retry/aggregation with an injected failing worker, ParseSpec edge cases).
- Control plane over each transport (grpc, http-json, nats, uds, uds+shm), workers with 2 threads: all edge datasets at
  S=48 B=5000 (ship_data false and true), default S=48 B=150,000 (false/true; nats false only), S=480 B=150,000
  (grpc, uds+shm) and 5 invalid bodies -> 400: 90/90 checks match `expected/v2` (total_trades, sum_equity_bits,
  strategies_hash).
- httpserver POST /jobs: 14/14 (edge datasets, chunk 1/48/100, S=480, long B=2,000,000); contract_http.py still 161/161.
- recoverytest (grpc, uds, http-json; S=480, 1 thread per worker, kill at 40 ms so it lands mid-job): baseline and
  failure results correct, 1 retry each. A dead worker URL in `--workers` gives a correct result with retries;
  `--task-timeout-ms 1` gives 502 after 4 attempts.
- `go tool objdump` FMA count is 0 for simworker and httpserver.

## Regenerating the protobuf code
The generated `internal/benchpb/*.pb.go` files are committed. To regenerate them, install the plugins into `.tools/` (git-ignored):
```
GOBIN=$PWD/.tools go install google.golang.org/protobuf/cmd/protoc-gen-go@v1.36.12
GOBIN=$PWD/.tools go install google.golang.org/grpc/cmd/protoc-gen-go-grpc@v1.6.2
```
