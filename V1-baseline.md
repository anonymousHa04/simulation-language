## V1 — Baseline computational performance (single-process)

Establish a baseline comparison of all six languages before introducing concurrency, networking, or distributed architectures.

The objective is to measure how efficiently each language executes the same computational workload in a single process.

### A. Core computational workloads

Implement equivalent workloads in C, C++, Rust, Go, TypeScript/Node.js, and Python.

1. **Arithmetic intensive**
   - Large-scale integer and floating-point calculations.
   - Matrix multiplication.
   - Numerical operations with deterministic outputs.

2. **Memory intensive**
   - Large array allocation and traversal.
   - Sequential and random memory access.
   - Sorting large datasets.
   - Hash-map insertion, lookup, and deletion.

3. **Algorithmic**
   - Sorting.
   - Binary search.
   - Hashing.
   - Dynamic programming.
   - Graph traversal.

4. **Trading-specific simulation**
   - Generate deterministic OHLCV data.
   - Calculate moving averages and EMA.
   - Generate trading signals.
   - Simulate entries and exits.
   - Calculate portfolio equity, fees, P&L, and drawdown.
   - Process a fixed dataset sequentially without parallel workers.

### B. Measurements

For every workload, collect:

- Execution time
- Operations per second
- CPU utilization
- Peak resident memory (RSS)
- Memory allocation count, where measurable
- Allocation volume
- Garbage collection activity and pause time, where applicable
- Binary or executable size
- Compilation/build time
- Cold-start time
- Warm execution time

Keep compilation time separate from runtime performance.

### C. Test methodology

- Use identical input sizes and deterministic datasets.
- Run at least 10 repetitions for final results.
- Warm up JIT-based runtimes.
- Separate process startup from steady-state execution.
- Use optimized release builds.
- Document language-specific optimization flags.
- Verify output correctness across all implementations.
- Report medians, variability, and outliers.
- Avoid comparing different algorithms or data structures without explicitly identifying the difference.

### D. Baseline comparison

Produce a table for each workload showing:

| Metric | C | C++ | Rust | Go | TypeScript/Node.js | Python |
|---|---|---|---|---|---|---|
| Execution time | | | | | | |
| Throughput | | | | | | |
| Peak RSS | | | | | | |
| Allocation volume | | | | | | |
| Build time | | | | | | |
| Binary size | | | | | | |
| Cold-start time | | | | | | |

Do not create an arbitrary overall winner. Explain which language wins each workload and why.

### E. V1 conclusion

Identify:
- Best raw computational performance.
- Best memory efficiency.
- Best numerical processing performance.
- Best data-structure performance.
- Best startup characteristics.
- Best balance between performance and development complexity.

These findings become the baseline for V2, V3, and V4.

---

## Updated execution sequence

1. **V1:** Single-process computational baseline.
2. **V2:** Parallel simulation and backtesting.
3. **V3:** HTTP APIs, WebSockets, JSON, database, and queues.
4. **V4:** Hybrid architectures and cross-language communication.

Each phase must use reproducible inputs and preserve its raw results.

The final report must explicitly explain how concurrency changes the rankings from V1 to V2, and how networking and integration overhead change them again in V3 and V4.

## Updated repository structure

```text
trading-language-benchmarks/
├── README.md
├── environment/
├── src/
│   ├── c/
│   ├── cpp/
│   ├── rust/
│   ├── go/
│   ├── typescript/
│   └── python/
├── v1-baseline/
│   ├── arithmetic/
│   ├── memory/
│   ├── algorithms/
│   └── trading-simulation/
├── v2-parallel-simulation/
├── v3-backend-workloads/
├── v4-hybrid-architectures/
├── scripts/
├── raw-results/
├── analysis/
│   ├── v1-report.md
│   ├── v2-report.md
│   ├── v3-report.md
│   ├── v4-report.md
│   └── final-recommendation.md
└── results/
    ├── summary.csv
    ├── charts/
    └── benchmark-metadata.json
```

**Final requirement:** V1–V4 must be treated as one connected research project. Do not choose a production stack based only on the fastest V1 result. A language that wins a single-threaded benchmark may lose once parallelism, network I/O, memory pressure, and cross-service communication enter the picture.