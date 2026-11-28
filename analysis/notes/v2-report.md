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

{{table:v2/best_heavy}}

{{table:v2/scaling_heavy}}

{{table:v2/speedup_heavy}}

{{table:v2/scaling_spec}}

{{table:v2/correctness}}

## Caveats and corrections made during the run
- **Rust timer fix.** The first run's Rust compute times at W≥12 were wrong, as low as 13.9 ms on heavy and 0.4 ms on spec. The main thread started the clock *after* releasing the workers, so if it was descheduled, the workers ran untimed. The fix starts the clock between a "ready" barrier and a "go" barrier, which is how C does it. The Rust V2 data was re-measured after the fix (`verify.py v2 rust` passes). The original data is kept at `raw-results/v2/runs_final.jsonl.run1-rust-timer-bug`.
- **What's timed:** compute only, from releasing the work until all results are in. Dataset generation and thread start-up are reported separately in the raw data (`gen_ns`, `spawn_ns`).

{{table:v2/blocked}}
