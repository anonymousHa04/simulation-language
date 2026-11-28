# V1: single-process baseline

**Machine:** Apple M4 (4 performance + 6 efficiency cores), 16 GB RAM, macOS. All runs were timed one at a time on a quiet machine.

**Correctness:** every language's result equals the golden output for every workload. python-numpy implements only the workloads that vectorize: matmul, mem_seq, sort_std, binary_search and trading_seq. The others show "–" (not applicable). Its matmul is checked against a tolerance rather than bit-exactly, because numpy's BLAS sums in a different order.

**Method:** each cell is the median over process runs, ±half the interquartile range. "Cold" is the first in-process iteration (allocation, data generation and compute). "Warm" is the median of the later iterations. Process start is measured separately with hyperfine.

## Findings
1. **C, C++ and Rust are tied on most workloads** (within ±5% of C). The gaps that do exist come from the standard library, not the language:
   - **Sorting:** C++ `std::sort` and Rust `sort_unstable` are 4–7× faster than C's `qsort`, whose comparator is called through a function pointer.
   - **Hash map:** C++ `std::unordered_map` is 3.7× slower than the open-addressing maps in C and Rust.
   - **Merge sort:** Rust is 1.6× slower than C.
2. **Go is 0.85–2.7× C.** Half the workloads are within 1.4× (int_arith, float_arith, mem_random, hashing, bfs, trading_seq), and its sort beats C's `qsort` (0.85×). The outliers are memory-bandwidth and lookup work: mem_seq 2.5×, binary_search 2.7×, matmul 2.2×. On the trading kernel it is **1.39×**.
3. **TypeScript/Node is 0.4–15× C.** On the trading kernel it's **3.4×**. It's on par with C for float_arith (0.92×). Bulk memory is its weak spot: mem_seq is 14.7×.
4. **Pure Python is 5.9–206× C.** On the trading kernel it's **66×**, about 1.2 s against 18 ms. numpy only helps when the work is truly vectorized: matmul is 9× *faster* than C because it uses BLAS. The trading kernel is path-dependent (each bar depends on the position state), so numpy is still **60×** there.
5. **Cold vs warm:** the first iteration costs at most a few percent more than warm ones for the compiled languages. For TypeScript the JIT warm-up adds 1–10% on most workloads.
6. **Process start:** Rust 4.8 ms, Go 5.2 ms, C 5.4 ms, C++ 7.2 ms, Python 22.7 ms, Node 23.3 ms, python-numpy 68 ms. Most of the numpy figure is the numpy import.
7. **Memory:** C, C++ and Rust stay near the data size. Go uses about 2× the data. Node has about 50 MB of baseline RSS, and Python 18 MB.

_Median over process runs of each run's median warm iteration (iterations 2..K; K=1 languages use their single iteration). Unit: ms._

| workload | c | cpp | rust | go | typescript | python | python-numpy |
|---|---|---|---|---|---|---|---|
| int_arith | 56.7 ±0.12 | 56.7 ±0.0542 | 53.3 ±0.0513 | 56.2 ±0.29 | 231 ±3.13 | 6,239 ±64.6 | – |
| float_arith | 27.4 ±0.32 | 27.2 ±0.17 | 26.4 ±0.19 | 28.7 ±0.12 | 25.3 ±0.16 | 1,316 ±10.3 | – |
| matmul | 7.24 ±0.04 | 7.25 ±0.0186 | 7.27 ±0.0259 | 16.2 ±0.041 | 50.9 ±0.0862 | 1,028 ±3.63 | 0.77 ±0.00213 |
| mem_seq | 28.3 ±0.14 | 28.7 ±0.12 | 28.1 ±0.16 | 71.9 ±0.80 | 417 ±0.87 | 5,822 ±44.6 | 3,209 ±33.5 |
| mem_random | 1,202 ±30.8 | 1,209 ±32.5 | 1,248 ±38.1 | 1,275 ±49.5 | 1,675 ±34.2 | 7,050 ±150 | – |
| sort_std | 302 ±1.43 | 69.8 ±0.33 | 46.4 ±0.17 | 257 ±0.98 | 112 ±0.29 | 2,315 ±6.77 | 799 ±3.14 |
| hashmap | 103 ±0.44 | 383 ±1.63 | 100 ±0.37 | 178 ±1.20 | 609 ±1.46 | 1,992 ±7.79 | – |
| merge_sort | 37.5 ±0.0797 | 37.4 ±0.15 | 58.4 ±0.0445 | 61.6 ±0.0946 | 132 ±0.23 | 1,335 ±2.55 | – |
| binary_search | 93.6 ±0.69 | 96.0 ±1.45 | 110 ±1.10 | 257 ±0.67 | 396 ±0.57 | 4,348 ±15.7 | 1,353 ±7.52 |
| hashing | 23.2 ±0.0802 | 23.2 ±0.0627 | 23.1 ±0.0815 | 30.1 ±0.16 | 40.0 ±0.11 | 2,319 ±11.7 | – |
| lcs_dp | 8.05 ±0.0256 | 8.13 ±0.0324 | 8.08 ±0.0242 | 12.8 ±0.0227 | 40.6 ±0.0777 | 536 ±1.13 | – |
| bfs | 25.2 ±0.41 | 23.8 ±0.55 | 25.2 ±0.40 | 32.1 ±0.58 | 181 ±0.52 | 1,797 ±3.12 | – |
| trading_seq | 17.8 ±0.0677 | 17.8 ±0.0645 | 17.4 ±0.0604 | 24.7 ±0.0311 | 60.1 ±0.70 | 1,170 ±2.09 | 1,066 ±9.17 |

_Each run's warm time divided by C's median warm time. Unit: x (lower is faster)._

| workload | c | cpp | rust | go | typescript | python | python-numpy |
|---|---|---|---|---|---|---|---|
| int_arith | 1.00 ±0.0022 | 1.00 ±0.000956 | 0.94 ±0.000904 | 0.99 ±0.00505 | 4.08 ±0.0552 | 110 ±1.14 | – |
| float_arith | 1.00 ±0.0115 | 0.99 ±0.00611 | 0.96 ±0.00696 | 1.04 ±0.00436 | 0.92 ±0.00579 | 48.0 ±0.38 | – |
| matmul | 1.00 ±0.00553 | 1.00 ±0.00257 | 1.00 ±0.00358 | 2.24 ±0.00567 | 7.03 ±0.0119 | 142 ±0.50 | 0.11 ±0.000294 |
| mem_seq | 1.00 ±0.00482 | 1.02 ±0.00414 | 0.99 ±0.00584 | 2.54 ±0.0284 | 14.7 ±0.0307 | 206 ±1.58 | 114 ±1.19 |
| mem_random | 1.00 ±0.0256 | 1.01 ±0.0271 | 1.04 ±0.0317 | 1.06 ±0.0412 | 1.39 ±0.0285 | 5.87 ±0.13 | – |
| sort_std | 1.00 ±0.00474 | 0.23 ±0.00109 | 0.15 ±0.000572 | 0.85 ±0.00324 | 0.37 ±0.000961 | 7.68 ±0.0224 | 2.65 ±0.0104 |
| hashmap | 1.00 ±0.00429 | 3.73 ±0.0159 | 0.98 ±0.00363 | 1.74 ±0.0118 | 5.94 ±0.0143 | 19.4 ±0.076 | – |
| merge_sort | 1.00 ±0.00213 | 1.00 ±0.00409 | 1.56 ±0.00119 | 1.64 ±0.00252 | 3.52 ±0.00607 | 35.6 ±0.0681 | – |
| binary_search | 1.00 ±0.00741 | 1.03 ±0.0155 | 1.17 ±0.0117 | 2.74 ±0.00718 | 4.23 ±0.00613 | 46.5 ±0.17 | 14.5 ±0.0804 |
| hashing | 1.00 ±0.00347 | 1.00 ±0.00271 | 1.00 ±0.00352 | 1.30 ±0.00711 | 1.73 ±0.0047 | 100 ±0.51 | – |
| lcs_dp | 1.00 ±0.00318 | 1.01 ±0.00403 | 1.00 ±0.003 | 1.59 ±0.00282 | 5.05 ±0.00965 | 66.6 ±0.14 | – |
| bfs | 1.00 ±0.0164 | 0.95 ±0.0219 | 1.00 ±0.0158 | 1.27 ±0.0229 | 7.17 ±0.0208 | 71.3 ±0.12 | – |
| trading_seq | 1.00 ±0.00381 | 1.00 ±0.00363 | 0.98 ±0.0034 | 1.39 ±0.00175 | 3.38 ±0.0396 | 65.8 ±0.12 | 59.9 ±0.52 |

_First in-process iteration (allocation + data generation + compute) per process run. Unit: ms._

| workload | c | cpp | rust | go | typescript | python | python-numpy |
|---|---|---|---|---|---|---|---|
| int_arith | 56.8 ±0.19 | 56.7 ±0.10 | 53.1 ±0.25 | 55.9 ±0.16 | 232 ±4.80 | 6,239 ±64.6 | – |
| float_arith | 28.1 ±0.48 | 27.7 ±0.27 | 26.4 ±0.15 | 28.8 ±0.45 | 26.6 ±0.26 | 1,316 ±10.3 | – |
| matmul | 7.42 ±0.0356 | 7.45 ±0.0563 | 7.44 ±0.036 | 16.4 ±0.0718 | 55.4 ±0.39 | 1,028 ±3.63 | 1.13 ±0.0314 |
| mem_seq | 32.1 ±0.93 | 31.8 ±0.53 | 31.8 ±0.52 | 73.9 ±0.99 | 427 ±2.01 | 5,822 ±44.6 | 3,199 ±12.2 |
| mem_random | 1,254 ±34.3 | 1,240 ±33.9 | 1,274 ±34.8 | 1,332 ±52.6 | 1,759 ±19.4 | 7,050 ±150 | – |
| sort_std | 301 ±1.13 | 70.7 ±0.40 | 47.5 ±0.16 | 257 ±2.20 | 113 ±0.53 | 2,315 ±6.77 | 798 ±1.44 |
| hashmap | 107 ±0.52 | 380 ±1.89 | 105 ±0.51 | 177 ±0.73 | 641 ±2.02 | 1,992 ±7.79 | – |
| merge_sort | 38.1 ±0.11 | 37.8 ±0.18 | 58.4 ±0.39 | 61.6 ±0.24 | 134 ±0.26 | 1,335 ±2.55 | – |
| binary_search | 98.5 ±0.41 | 96.4 ±0.97 | 111 ±1.34 | 254 ±1.39 | 397 ±3.07 | 4,348 ±15.7 | 1,362 ±3.97 |
| hashing | 24.0 ±0.0914 | 24.0 ±0.0933 | 24.2 ±0.14 | 30.3 ±0.10 | 42.0 ±0.14 | 2,319 ±11.7 | – |
| lcs_dp | 8.22 ±0.0867 | 8.24 ±0.0371 | 8.45 ±0.0964 | 13.0 ±0.0443 | 41.9 ±0.0853 | 536 ±1.13 | – |
| bfs | 26.9 ±0.32 | 26.0 ±0.59 | 28.2 ±0.61 | 34.4 ±0.42 | 185 ±0.87 | 1,797 ±3.12 | – |
| trading_seq | 18.3 ±0.0771 | 18.2 ±0.0629 | 17.7 ±0.14 | 25.4 ±0.0962 | 65.9 ±1.06 | 1,170 ±2.09 | 1,057 ±7.95 |

_`run_v1.sh noop` exec to exit, hyperfine -N, 5 warm-up runs (ms)._

| lang | median | stdev | min | max | n |
|---|---|---|---|---|---|
| c | 5.35 | 0.19 | 5.15 | 6.17 | 30 |
| cpp | 7.24 | 0.16 | 6.99 | 7.58 | 30 |
| rust | 4.77 | 0.14 | 4.53 | 5.10 | 30 |
| go | 5.17 | 0.22 | 4.97 | 5.74 | 30 |
| typescript | 23.3 | 0.34 | 22.8 | 24.3 | 30 |
| python | 22.7 | 0.43 | 21.8 | 23.6 | 30 |
| python-numpy | 68.2 | 6.69 | 66.3 | 98.0 | 30 |

_Peak RSS of the whole process (/usr/bin/time -l). Unit: MB._

| workload | c | cpp | rust | go | typescript | python | python-numpy |
|---|---|---|---|---|---|---|---|
| int_arith | 1.39 ±0 | 8.65 ±0 | 1.54 ±0 | 4.13 ±0.0369 | 53.3 ±0.0492 | 17.7 ±0.00819 | – |
| float_arith | 1.39 ±0 | 8.65 ±0 | 1.54 ±0 | 4.22 ±0.0635 | 54.6 ±0.0205 | 17.7 ±0.0287 | – |
| matmul | 4.96 ±0 | 8.65 ±0 | 5.11 ±0 | 9.91 ±0.0369 | 72.4 ±0.0573 | 35.5 ±0.0983 | 37.7 ±0.0143 |
| mem_seq | 68.6 ±0 | 68.7 ±0 | 68.7 ±0 | 140 ±0.0737 | 263 ±0.23 | 84.8 ±0.0164 | 1,045 ±0.0143 |
| mem_random | 68.6 ±0 | 68.7 ±0 | 68.7 ±0 | 140 ±0.086 | 263 ±0.0328 | 86.7 ±0.084 | – |
| sort_std | 17.4 ±0 | 17.6 ±0 | 17.6 ±0 | 37.2 ±0.0573 | 136 ±0.0451 | 208 ±0.0758 | 309 ±0.11 |
| hashmap | 68.9 ±0.00614 | 78.8 ±0.00819 | 39.6 ±0 | 41.1 ±1.17 | 415 ±42.3 | 286 ±0.0287 | – |
| merge_sort | 9.49 ±0 | 9.62 ±0 | 9.63 ±0 | 17.2 ±1.53 | 96.2 ±0.0778 | 67.9 ±0.0737 | – |
| binary_search | 17.4 ±0 | 17.6 ±0 | 17.6 ±0 | 37.3 ±0.0451 | 138 ±0.0512 | 178 ±0.00614 | 327 ±0.11 |
| hashing | 18.2 ±0.00614 | 18.4 ±0 | 18.4 ±0 | 38.9 ±0.33 | 122 ±0.0307 | 171 ±0.041 | – |
| lcs_dp | 1.45 ±0.00819 | 8.65 ±0 | 1.61 ±0 | 4.50 ±0.041 | 54.2 ±0.084 | 17.9 ±0.11 | – |
| bfs | 45.6 ±0 | 47.8 ±0 | 47.8 ±0 | 63.3 ±0.0676 | 155 ±0.0532 | 122 ±0.0205 | – |
| trading_seq | 8.75 ±0.00819 | 8.65 ±0 | 8.90 ±0 | 16.8 ±0.58 | 105 ±0.87 | 43.0 ±0.0164 | 59.2 ±0.0143 |

_Clean release build wall time (s) and total size of bin/ or dist/ outputs (MB)._

| lang | median s | min | max | n | outputs MB |
|---|---|---|---|---|---|
| c | 1.49 | 1.48 | 1.49 | 3 | 0.34 |
| cpp | 10.9 | 10.8 | 11.4 | 3 | 9.24 |
| rust | 2.46 | 1.97 | 51.5 | 3 | 16.8 |
| go | 14.9 | 13.2 | 15.3 | 3 | 99.0 |
| typescript | 0.90 | 0.73 | 1.61 | 3 | 0.10 |
| python | 0.92 | 0.75 | 1.61 | 3 | 0 |

## Caveats
- **Build times are clean release builds** of each language's whole `src/<lang>` tree, including the V3/V4 binaries for Go and Rust. Go's 99 MB of output is several statically linked binaries. Rust's maximum of 51 s is a cold dependency build; its median of 2.5 s is with the cache warm.
- **One core is not the same as one machine.** These are single-threaded numbers on an M4 performance core. V2 covers parallel scaling.

_Cases that did not produce a valid measurement._

None.
