# V2: parallel backtesting

**Workload:** the SPEC §2 strategy kernel over many strategies in parallel. "spec" is S=48, B=150,000. "heavy" is S=480, B=150,000. W is the worker count, where W=0 means a sequential run with no threading.

**Parallel mechanisms:**
- C uses pthreads, C++ std::thread, Rust scoped threads and Go goroutines.
- Node uses worker_threads.
- Python uses one of three: multiprocessing (`python`), threads under the GIL (`python-threads`), or free-threaded CPython 3.15 (`python-ft`).

All of them pull strategy indices from a shared atomic counter.

**Correctness:** every one of the 1,620 runs matches the golden `strategies_hash` and `sum_equity_bits` exactly (table below). Each strategy's result is identical whichever worker ran it.

## Findings
1. **C, C++, Rust and Go scale almost perfectly up to 3 workers** (2.92–2.93× at W=3). They reach 6.6–7.1× at W=10, which is all 10 cores. Past 10 they flatten, because this M4 has 4 performance and 6 efficiency cores, so the cores aren't equal. Best heavy times:
   - **Rust 23.2 ms**
   - **C++ 24.9 ms**
   - **C 25.3 ms**
   - **Go 31.2 ms**: the same scaling as the others, starting from a 1.4× slower single thread.
2. **Node tops out at about 2.8×**, around W=8–10, with a best of 125 ms. Each worker_thread is a separate V8 isolate, so it adds memory (195 MB peak) and coordination overhead, and on the spec size it gets *slower* past W=6.
3. **Python:**
   - multiprocessing reaches 4.6×, from 10.0 s down to 2.19 s.
   - **free-threaded 3.15 reaches 4.8×** (2.32 s) with real shared-memory threads, but its single-thread speed is about 11% slower than standard CPython.
   - GIL threads give exactly 1.00× at every W, as expected.
   - Even the best Python is about **90× slower than Rust** on this workload.
4. **numpy doesn't fit this kernel.** It's 1.26 s sequential against 10.0 s for pure Python, but the per-bar state machine can't be vectorized across bars, and it has no parallel mode here.

_Heavy config at each language's fastest worker count._

| lang | best W | compute ms | total ms | peak RSS MB | CPU util (cores) |
|---|---|---|---|---|---|
| c | 16 | 25.3 ±0.15 | 26.9 ±0.20 | 7.21 ±0.0123 | 7.83 ±0.17 |
| cpp | 10 | 24.9 ±0.30 | 26.4 ±0.30 | 7.09 ±0.00614 | 7.67 ±0.12 |
| rust | 10 | 23.2 ±0.0533 | 24.5 ±0.0595 | 7.32 ±0.00614 | 7.33 ±1.83 |
| go | 12 | 31.2 ±0.27 | 33.9 ±0.31 | 10.7 ±0.0307 | 7.38 ±0.94 |
| typescript | 10 | 125 ±3.25 | 160 ±2.72 | 195 ±0.56 | 7.53 ±0.0875 |
| python | 10 | 2,190 ±10.3 | 2,495 ±12.6 | 58.0 ±0.0205 | 8.31 ±0.0514 |
| python-numpy | 0 | 1,256 ±5.28 | 1,459 ±1.80 | 60.0 ±0.0696 | 0.99 ±4.53e-05 |
| python-threads | 0 | 10,003 ±13.6 | 10,185 ±14.1 | 48.7 ±0.0307 | 1.00 ±0.000368 |
| python-ft | 16 | 2,323 ±8.73 | 2,487 ±8.46 | 71.3 ±0.041 | 8.80 ±0.0232 |

_V2 compute_ns (release work -> all results) for config heavy; W=0 is sequential. Unit: ms._

| workers | c | cpp | rust | go | typescript | python | python-numpy | python-threads | python-ft |
|---|---|---|---|---|---|---|---|---|---|
| 0 | 168 ±0.0996 | 167 ±0.0703 | 159 ±0.0932 | 223 ±0.0638 | 352 ±1.23 | 10,029 ±17.0 | 1,256 ±5.28 | 10,003 ±13.6 | 11,152 ±35.2 |
| 1 | 168 ±0.047 | 167 ±0.0538 | 159 ±0.24 | 223 ±0.0854 | 334 ±7.14 | 12,055 ±32.2 | – | 10,003 ±30.3 | 11,508 ±28.6 |
| 2 | 84.9 ±0.0155 | 84.6 ±0.0225 | 81.3 ±0.0643 | 113 ±0.0106 | 248 ±2.00 | 6,186 ±64.1 | – | 10,008 ±15.1 | 6,034 ±72.2 |
| 3 | 57.3 ±0.00994 | 57.1 ±0.00898 | 55.0 ±0.0176 | 76.4 ±0.0146 | 196 ±3.42 | 4,497 ±17.2 | – | 10,007 ±14.2 | 4,362 ±18.6 |
| 4 | 46.7 ±0.0206 | 46.2 ±0.30 | 41.4 ±0.11 | 57.5 ±0.0733 | 164 ±1.20 | 3,392 ±21.6 | – | 10,021 ±13.7 | 3,348 ±9.53 |
| 6 | 35.8 ±0.21 | 34.8 ±0.33 | 32.4 ±0.0562 | 44.0 ±0.10 | 138 ±0.33 | 2,786 ±3.46 | – | 10,018 ±8.12 | 3,030 ±12.1 |
| 8 | 29.1 ±0.31 | 28.5 ±0.55 | 26.7 ±0.0499 | 35.8 ±0.13 | 125 ±0.26 | 2,404 ±3.27 | – | 10,033 ±18.2 | 2,726 ±8.42 |
| 10 | 25.5 ±0.26 | 24.9 ±0.30 | 23.2 ±0.0533 | 31.4 ±0.31 | 125 ±3.25 | 2,190 ±10.3 | – | 10,027 ±12.5 | 2,462 ±9.44 |
| 12 | 25.7 ±0.47 | 25.2 ±0.20 | 23.3 ±0.0694 | 31.2 ±0.27 | 133 ±4.13 | 2,192 ±3.07 | – | 10,053 ±11.7 | 2,394 ±12.0 |
| 16 | 25.3 ±0.15 | 25.2 ±0.30 | 23.3 ±0.18 | 31.4 ±0.51 | 153 ±16.6 | 2,199 ±3.60 | – | 10,035 ±10.5 | 2,323 ±8.73 |

_Median W=0 compute divided by each run's compute (heavy config). Unit: x vs W=0._

| workers | c | cpp | rust | go | typescript | python | python-numpy | python-threads | python-ft |
|---|---|---|---|---|---|---|---|---|---|
| 0 | 1.00 ±0.000594 | 1.00 ±0.000421 | 1.00 ±0.000585 | 1.00 ±0.000286 | 1.00 ±0.00349 | 1.00 ±0.00169 | 1.00 ±0.00422 | 1.00 ±0.00136 | 1.00 ±0.00315 |
| 1 | 1.00 ±0.00028 | 1.00 ±0.000322 | 1.00 ±0.00148 | 1.00 ±0.000382 | 1.05 ±0.0219 | 0.83 ±0.00222 | – | 1.00 ±0.00302 | 0.97 ±0.00241 |
| 2 | 1.97 ±0.000359 | 1.97 ±0.000524 | 1.96 ±0.00155 | 1.97 ±0.000185 | 1.42 ±0.0114 | 1.62 ±0.0167 | – | 1.00 ±0.00151 | 1.85 ±0.0219 |
| 3 | 2.93 ±0.000508 | 2.92 ±0.00046 | 2.89 ±0.000926 | 2.92 ±0.000559 | 1.80 ±0.0311 | 2.23 ±0.00851 | – | 1.00 ±0.00142 | 2.56 ±0.0109 |
| 4 | 3.59 ±0.00158 | 3.61 ±0.0232 | 3.84 ±0.00979 | 3.89 ±0.00496 | 2.15 ±0.0157 | 2.96 ±0.0187 | – | 1.00 ±0.00136 | 3.33 ±0.00949 |
| 6 | 4.69 ±0.0272 | 4.80 ±0.0451 | 4.90 ±0.00849 | 5.08 ±0.012 | 2.55 ±0.00606 | 3.60 ±0.00447 | – | 1.00 ±0.000809 | 3.68 ±0.0146 |
| 8 | 5.75 ±0.0615 | 5.87 ±0.11 | 5.95 ±0.0111 | 6.24 ±0.0232 | 2.81 ±0.00572 | 4.17 ±0.00568 | – | 1.00 ±0.00181 | 4.09 ±0.0127 |
| 10 | 6.58 ±0.0688 | 6.71 ±0.0799 | 6.86 ±0.0158 | 7.11 ±0.071 | 2.82 ±0.0728 | 4.58 ±0.0215 | – | 1.00 ±0.00125 | 4.53 ±0.0174 |
| 12 | 6.52 ±0.12 | 6.64 ±0.0509 | 6.84 ±0.0204 | 7.16 ±0.0624 | 2.64 ±0.0821 | 4.58 ±0.0064 | – | 1.00 ±0.00116 | 4.66 ±0.0235 |
| 16 | 6.63 ±0.0382 | 6.64 ±0.0788 | 6.82 ±0.052 | 7.11 ±0.11 | 2.30 ±0.24 | 4.56 ±0.00749 | – | 1.00 ±0.00104 | 4.80 ±0.0181 |

_V2 compute_ns (release work -> all results) for config spec; W=0 is sequential. Unit: ms._

| workers | c | cpp | rust | go | typescript | python | python-numpy | python-threads | python-ft |
|---|---|---|---|---|---|---|---|---|---|
| 0 | 17.0 ±0.0759 | 16.9 ±0.0725 | 16.1 ±0.0767 | 22.7 ±0.13 | 60.4 ±0.70 | 1,005 ±1.68 | 909 ±4.82 | 1,003 ±0.82 | 1,115 ±3.62 |
| 1 | 17.0 ±0.0249 | 17.0 ±0.0365 | 16.2 ±0.0352 | 22.9 ±0.0183 | 55.9 ±0.66 | 1,207 ±3.59 | – | 1,005 ±5.45 | 1,153 ±2.96 |
| 2 | 8.68 ±0.00854 | 8.63 ±0.0101 | 8.26 ±0.0126 | 11.6 ±0.00479 | 30.8 ±0.34 | 615 ±1.51 | – | 1,006 ±1.62 | 609 ±1.49 |
| 3 | 5.84 ±0.00214 | 5.82 ±0.0033 | 5.61 ±0.0183 | 7.80 ±0.00364 | 23.2 ±0.13 | 414 ±1.13 | – | 1,005 ±0.47 | 408 ±0.60 |
| 4 | 4.81 ±0.0725 | 4.75 ±0.0589 | 4.28 ±0.06 | 6.25 ±0.12 | 21.7 ±0.46 | 343 ±2.58 | – | 1,008 ±1.27 | 358 ±0.66 |
| 6 | 3.80 ±0.0678 | 3.71 ±0.0545 | 3.53 ±0.00976 | 4.79 ±0.10 | 20.8 ±0.25 | 288 ±1.85 | – | 1,007 ±1.16 | 357 ±4.53 |
| 8 | 3.14 ±0.0363 | 3.10 ±0.0443 | 2.87 ±0.0169 | 4.03 ±0.0791 | 23.0 ±0.90 | 250 ±3.00 | – | 1,008 ±1.65 | 327 ±2.28 |
| 10 | 2.75 ±0.10 | 2.61 ±0.0864 | 2.70 ±0.13 | 3.47 ±0.15 | 33.8 ±1.64 | 227 ±1.07 | – | 1,009 ±0.89 | 296 ±3.32 |
| 12 | 2.82 ±0.0734 | 2.74 ±0.0404 | 2.60 ±0.0805 | 3.63 ±0.13 | 43.2 ±4.88 | 226 ±1.55 | – | 1,009 ±0.91 | 261 ±2.31 |
| 16 | 2.78 ±0.0811 | 2.71 ±0.0967 | 2.54 ±0.02 | 3.41 ±0.0907 | 50.4 ±4.65 | 224 ±1.61 | – | 1,009 ±1.22 | 251 ±3.16 |

_Runs whose strategies_hash and sum_equity_bits equal the golden._

| config | c | cpp | rust | go | typescript | python | python-numpy | python-threads | python-ft |
|---|---|---|---|---|---|---|---|---|---|
| spec | 100/100 | 100/100 | 100/100 | 100/100 | 100/100 | 100/100 | 10/10 | 100/100 | 100/100 |
| heavy | 100/100 | 100/100 | 100/100 | 100/100 | 100/100 | 100/100 | 10/10 | 100/100 | 100/100 |

## Caveats and corrections made during the run
- **Rust timer fix.** The first run's Rust compute times at W≥12 were wrong, as low as 13.9 ms on heavy and 0.4 ms on spec. The main thread started the clock *after* releasing the workers, so if it was descheduled, the workers ran untimed. The fix starts the clock between a "ready" barrier and a "go" barrier, which is how C does it. The Rust V2 data was re-measured after the fix (`verify.py v2 rust` passes). The original data is kept at `raw-results/v2/runs_final.jsonl.run1-rust-timer-bug`.
- **What's timed:** compute only, from releasing the work until all results are in. Dataset generation and thread start-up are reported separately in the raw data (`gen_ns`, `spawn_ns`).

_Cases that did not produce a valid measurement._

None.
