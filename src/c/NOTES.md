# C implementation

## Toolchain
- Apple clang 21.0.0 (clang-2100.1.1.101), target arm64-apple-darwin25.6.0, macOS libc (libSystem).
- No third-party libraries. V2 uses POSIX threads and C11 `<stdatomic.h>`.

## Build
`./build.sh` (idempotent, prints `build_wall_ms=`), outputs `bin/v1bench` and `bin/backtest`:
```
clang -std=c11 -O3 -mcpu=native -ffp-contract=off -Wall -Wextra -Wpedantic -o bin/v1bench  v1bench.c backtest_core.c common.c -lm
clang -std=c11 -O3 -mcpu=native -ffp-contract=off -Wall -Wextra -Wpedantic -pthread -o bin/backtest backtest.c backtest_core.c common.c -lm
```
- `-ffp-contract=off` is mandatory (SPEC 0: no FMA). `-ffast-math` is never used.
- `CC` may be overridden from the environment.
- `run_v1.sh` and `run_v2.sh` resolve their own directory and `exec` the binary.

## Layout
- `common.h/.c`: xorshift32, FNV-1a, double bit pattern, monotonic clock, counting allocator.
- `backtest_core.h/.c`: SPEC section 2 (datasets, strategy kernel, aggregate, per-strategy JSON).
  `v1bench trading_seq` and `backtest` both use it.
- `v1bench.c`: SPEC section 1 workloads plus the driver.
- `backtest.c`: SPEC section 3 driver.

## Deviations and implementation choices
- **hashmap**: C has no standard hash map, so the table is hand-rolled:
  - Open addressing with linear probing. Keys and values are stored in two parallel `uint32_t` arrays.
  - Fibonacci (multiplicative) hashing: `(key * 2654435769u) >> (32 - log2cap)`.
  - The table starts with 16 slots and doubles when the load factor would go above 1/2. The workload
    does not pre-size it, so growth cost is measured, as it is for the other languages' maps.
  - The empty-slot sentinel is key `0xFFFFFFFF`. Workload keys are always `< keyspace`, so they can never equal it.
  - **Deletion uses backward-shift, with no tombstones.** After a key is removed, the rest of its probe run is
    scanned, and each entry whose home slot is not cyclically in `(hole, j]` moves back into the hole.
    Probe chains stay short, and the delete phase leaves no tombstones behind to slow later lookups.
- **sort_std**: libc `qsort` with a `(a > b) - (a < b)` comparator. On macOS, `qsort` is an
  introsort-style quicksort that calls the comparator through a function pointer. That indirect call
  is the main reason it is slower than C++ `std::sort`. This is intentional: the benchmark measures
  "the standard library sort".
- **lcs_dp**: the DP rows are `int32_t`, and the sequences are `uint8_t`.
- **bfs**: the degree counts accumulate straight into `off[u+1]`, then an in-place prefix sum turns
  them into the exclusive offsets. `pos` is a copy of `off[0..V)`. The result is the same as the
  spec's `deg`, then `off`, then `pos` sequence.
- **Strategy hash**: FNV-1a is a streaming hash, so each `"<s>:...;"` part is hashed as it is formatted
  instead of building the whole string first. The result is identical.

## Allocation counting (`alloc_count` / `alloc_bytes`)
- All benchmark allocations go through `xmalloc`, `xcalloc` and `xrealloc` in `common.c`. These call libc
  and increment two global counters: one call, and the bytes requested. A realloc counts as one
  allocation of its new size. `xfree` does not count. The wrappers abort on OOM.
- The counters cover all iterations. The driver's own `iters_ns` array uses plain `malloc` and is
  not counted. libc-internal allocations, such as stdio buffers and qsort internals, are not visible.
- `gc_count` and `gc_pause_ns` are always `null`, because C has no GC.
- The counters are not atomic. They are only touched on the main thread: in V2, worker threads never
  allocate. `backtest` does not report alloc fields.

## V2 concurrency
- `--workers 0`: a plain loop in the main thread. No pthreads, atomics or mutexes run.
- `--workers W`: W `pthread`s are created. Each takes a mutex, increments `ready`, signals a condvar,
  and waits for `go`. `spawn_ns` runs from the first `pthread_create` until all W are ready. The main
  thread then sets `go` and broadcasts, which starts `compute_ns`. Workers then call
  `atomic_fetch_add_explicit(&next, 1, memory_order_relaxed)` to claim strategy indices one at a time. Each
  result goes into its own slot of a shared array, so no lock is needed. The `pthread_join` calls
  provide the happens-before edge for reading results. `compute_ns` ends after the last join.
- The dataset is generated once on the main thread and is then only read.
- Aggregation always runs in strategy-index order, no matter which worker computed each strategy.
- Default `--bars` when omitted: 150000 (`default`), 2000000 (`long`), 5000 (edge datasets).

## Timing
`now_ns()` uses `clock_gettime_nsec_np(CLOCK_UPTIME_RAW)` on macOS. That clock has true nanosecond
resolution, is monotonic, and does not advance during system sleep. macOS `CLOCK_MONOTONIC` is only
microsecond-granular. On other platforms, `now_ns()` falls back to `clock_gettime(CLOCK_MONOTONIC)`.

## V3 / V4
- `./build.sh` also builds `bin/httpserver`, `bin/wsserver`, `bin/jsonbench`, `bin/dbbench` (Homebrew: yyjson, libwebsockets, libpq, hiredis, cnats; picohttpparser vendored).
- Run wrappers: `run_http.sh`, `run_ws.sh`, `run_json.sh`, `run_db.sh`.
- `dbbench`: libpq (prepared statements, text params; `pg_copy` extra phase via COPY), hiredis sync, cnats. `--table`/`--subject` override names for isolated test runs. Verified count 210000 / sum_qty 115305000.
- `POST /jobs` (SPEC 6.3): runs on the request's event-loop thread, which spawns min(T, tasks) pthreads pulling chunk indices from an atomic counter (same mechanism as V2 `backtest`). Datasets are cached per (name, bars) on first use (max 16, never freed); `elapsed_ns` excludes that one-time generation. `ship_data` is accepted and ignored (nothing to ship in-process); `retries` is always 0. Threads are created per job, so that cost is in the measurement.
