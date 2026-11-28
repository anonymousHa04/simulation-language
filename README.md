# Trading-platform language benchmarks

A reproducible comparison of **C, C++, Rust, Go, TypeScript/Node and Python** for a stock-trading platform. The same algorithms are implemented in every language and checked against golden outputs:

| Phase | What it measures |
|---|---|
| **V1** | Single-process workloads, including the trading kernel |
| **V2** | Parallel backtesting |
| **V3** | HTTP API, WebSocket fan-out, JSON, Postgres/Redis/NATS |
| **V4** | Hybrid architectures and the cost of crossing a language boundary |

- **Results:** start with [analysis/final-recommendation.md](analysis/final-recommendation.md).
- **Phase reports:** [V1](analysis/v1-report.md), [V2](analysis/v2-report.md), [V3](analysis/v3-report.md) and [V4](analysis/v4-report.md).
- **Specification:** [SPEC.md](SPEC.md) is the normative spec: algorithms, workloads, ports and output formats.

## Repository layout
| Path | Contents |
|---|---|
| `SPEC.md` | What every implementation must do, bit for bit |
| `src/<lang>/` | One implementation per language, with `build.sh`, `run_*.sh` launchers and `NOTES.md` (libraries, choices, deviations) |
| `src/python-{numpy,threads,ft,orjson,msgspec}/`, `src/go`, `src/cpp` variants | Variant launchers: numpy, GIL threads, free-threaded 3.15, alternative JSON libraries |
| `tools/` | Go load and boundary tools: `wsload`, `boundary`, and the reference servers `httpref` and `wsref` |
| `expected/` | Golden outputs every implementation must reproduce |
| `scripts/` | Runners (`bench_*.py`), correctness gates (`verify*.py`, `verify_all.sh`, `contract_*.py`), `analyze.py`, `make_reports.py` |
| `raw-results/` | Every raw measurement (JSONL) and the run logs; `*.run1-*` files are superseded first-run data, kept for the record |
| `results/` | `summary.csv`, `benchmark-metadata.json`, `tables/<phase>/*.md`, `charts/*.png` (not in git; rebuild with `python3 scripts/analyze.py`) |
| `analysis/` | Reports: hand-written findings (`analysis/notes/`) combined with the generated tables |
| `environment/` | Machine and toolchain details for the published run |

## Reproduce

These steps were tested on macOS on Apple Silicon. The published run used an Apple M4 with 10 cores and 16 GB of RAM. Toolchain versions are in [environment/versions.txt](environment/versions.txt).

### 1. Prerequisites (Homebrew)
```bash
brew install go rust node uv cmake protobuf grpc boost glaze nlohmann-json yyjson libwebsockets \
             hiredis cnats libpq libpqxx postgresql@17 redis nats-server oha hyperfine
uv python install 3.15 3.15t        # CPython 3.15 and free-threaded 3.15t (python-ft)
```

### 2. Build everything
```bash
for l in c cpp rust go typescript python; do src/$l/build.sh; done
tools/build.sh                       # wsload, boundary, httpref, wsref, echoworker
src/python/ffi/rust/build.sh         # PyO3 module tlb_rust (the C++ ctypes FFI is built by src/python/build.sh)
scripts/sysinfo.sh                   # records environment/ for this machine
```

### 3. Start the services
```bash
scripts/services.sh start            # Postgres :5432 (db "bench"), Redis :6379, NATS :4222 (max_payload 8MB, scripts/nats.conf)
# Alternative: docker compose up -d   (same services; adds VM network latency on macOS, so it wasn't used for the published numbers)
```

### 4. Verify correctness before timing
```bash
scripts/verify_all.sh                # one PASS/FAIL line per check; it must end with fails=0
```
This covers:
- V1 and V2 goldens for every language.
- The HTTP contract (161 checks) and the WebSocket contract.
- `/jobs` (285 checks).
- DB verification (count 210000, sum_qty 115305000).
- JSON checksums.
- Control planes over NATS and Unix sockets.

### 5. Timed run
Quit other apps and Docker, keep the Mac on AC power, and leave it alone. The run takes about 3–4 hours and keeps the Mac awake with caffeinate.
```bash
nohup scripts/run_all.sh > raw-results/logs/run_all.out 2>&1 &
tail -f raw-results/logs/status.txt   # one line per phase; full logs are in raw-results/logs/<phase>.log
```
- **All phases:** `v1 v2spec v2heavy v3http v3ws v3json v3db v4 analyze`.
- **A subset:** pass phase names, for example `scripts/run_all.sh v3http analyze`.
- **Optional recovery case:** `python3 scripts/bench_v4.py --cases recovery_long` runs recovery with a job big enough to still be running at the kill.

### 6. Tables and reports
```bash
python3 scripts/analyze.py           # raw-results/ -> results/ (summary.csv, metadata, tables, charts)
python3 scripts/make_reports.py      # analysis/notes/*.md + results/tables -> analysis/*.md
```

## Rules the benchmark follows
- **Every number comes from a real run.** Cases that couldn't be measured are listed as BLOCKED or FAIL, with the reason, in `results/tables/<phase>/blocked.md`.
- **Identical algorithms in every language.** All implementations must reproduce the SPEC §2 kernel bit for bit, which is verified with hashes of every strategy's result.
- **Medians with variability.** Tables report the median ± half the interquartile range. `summary.csv` also has p25/p75, min/max, mean, stdev and n.
- **Cold and warm measured separately,** along with process start and server start to READY.
- **One benchmark at a time** on a quiet machine.

## Known limits of the published run
- **One host with loopback networking.** The load generators run on the same 10 cores as the servers.
- **macOS limits:** about 16k ephemeral ports with a 30 s TIME_WAIT, and a listen backlog of 128. These bound the WebSocket case with 10,000 clients and the HTTP burst without keep-alive.
- **Corrections during the published run:** a few runner and implementation bugs were fixed and their cases re-measured, including the Rust V2 timer, the Go control plane's idle-connection cap, and the WebSocket runner's process kill. Each fix is described in the "Caveats" section of its phase report, and the superseded data is kept as `raw-results/**/*.run1-*`.
