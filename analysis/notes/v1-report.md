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

{{table:v1/runtime_warm}}

{{table:v1/relative_to_c}}

{{table:v1/runtime_cold}}

{{table:v1/process_start}}

{{table:v1/memory}}

{{table:v1/build}}

## Caveats
- **Build times are clean release builds** of each language's whole `src/<lang>` tree, including the V3/V4 binaries for Go and Rust. Go's 99 MB of output is several statically linked binaries. Rust's maximum of 51 s is a cold dependency build; its median of 2.5 s is with the cache warm.
- **One core is not the same as one machine.** These are single-threaded numbers on an M4 performance core. V2 covers parallel scaling.

{{table:v1/blocked}}
