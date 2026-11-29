# Final Benchmark & Performance Report

**Environment:** Linux (WSL2 Ubuntu 24.04), GCC 13.3.0 (`-O3 -march=native -DNDEBUG`), 8-core x86_64 CPU @ 2.61 GHz (48 KiB L1D, 1.25 MiB L2, 8 MiB L3, AVX2 + AVX-512), 7.6 GiB RAM.

---

## 1. Scalar vs. SIMD Kernels (`BM_FilterCompareInt64`, 1024-row chunk)

Measured via `vec_benchmarks --benchmark_filter=BM_FilterCompareInt64 --benchmark_min_time=0.1s` (`release` preset):

| Backend | Pre-M12.1 Time | Post-M12.1 Time | Throughput | Speedup vs. Scalar |
|---|---:|---:|---:|---:|
| **Scalar** (branchless compaction in M12.1) | 2,864 ns | **1,103 ns** | 1.01 G items/s | 1.00x (2.60x vs. branched) |
| **AVX2** | 603 ns | **536 ns** | 2.07 G items/s | **2.06x** |
| **AVX-512** | 549 ns | **608 ns** | 1.82 G items/s | **1.81x** |

---

## 2. Hot-Path Kernel & Late Materialization Optimizations (`50K` `lineitem`)

| Benchmark | Baseline | After M12.1 (Branchless + Prefetch) | After M12.2 (Late Materialization) | Total Speedup |
|---|---:|---:|---:|---:|
| `BM_Filter/5` (`qty < 5`) | 682.0 µs | 444.8 µs | 702.7 µs | — |
| `BM_Filter/25` (`qty < 25`) | 898.9 µs | 643.3 µs | **619.0 µs** | **1.45x** |
| `BM_Filter/45` (`qty < 45`) | 1,292.5 µs | 1,243.4 µs | **709.1 µs** | **1.82x** |
| `BM_TpchQuery` **Q1** | 9.12 ms | — | **7.11 ms** | **1.28x** |
| `BM_TpchQuery` **Q6** | 4.24 ms | — | **2.89 ms** | **1.47x** |

**Block-Size Tuning (`VEC_VECTOR_SIZE`):**
- `VEC_VECTOR_SIZE = 1024` (8 KiB per 64-bit column) fits active working-set vectors inside the 48 KiB L1D cache.
- Increasing to `VEC_VECTOR_SIZE = 2048` regressed `BM_Filter/25` (`619.0 µs` -> `1,131.8 µs`) and `Q1` (`7.11 ms` -> `11.79 ms`) due to L1D cache spilling. Kept `kVectorSize = 1024` and `kRowGroupSize = 65536`.

---

## 3. Single-Core SF=1 Targets & Multi-Core Scaling (1 vs. N Cores)

Measured via `vec_sf_bench` (`release` preset):

### SF=1 Single-Core Targets (`6M` `lineitem`, `1.5M` `orders`, `150K` `customer`, `10K` `supplier`)

| Query | Measured (1T) | Target | Status | `EXPLAIN ANALYZE` Bottleneck |
|---|---:|---:|---|---|
| **Q6** | 378.56 ms | < 25 ms | MISS | 5-way `AND` `Filter` (`442.73 ms`, recursive eval; cyclic dates give `rg_skipped=0`) |
| **Q1** | 927.82 ms | < 80 ms | MISS | `HashAggregate` (`650.91 ms` / 73% of runtime; per-row `ScalarValue` key map) |
| **Q3** | 747.03 ms | < 150 ms | MISS | `HashJoin` (`301.25 ms` on 3.9M probe x 161K build) + `HashAggregate` (`85.17 ms`) + `Sort` (`49.79 ms`) |
| **Q5** | 2,656.29 ms | < 150 ms | MISS | Default `libopt` join order probes 6M `lineitem` vs `supplier` (`1.2M` intermediate rows) + `792.00 ms` top join |

### Multi-Core Scaling (`1T / 2T / 4T / 8T`)

| Dataset & Query | 1T | 2T | 4T | 8T | Best Speedup |
|---|---:|---:|---:|---:|---:|
| **SF=1 Q5** | 2,541.11 ms | 1,705.82 ms | 796.33 ms | **537.79 ms** | **4.73x** (8T) |
| **SF=1 Q3** | 743.69 ms | 555.25 ms | 522.32 ms | **382.07 ms** | **1.95x** (8T) |
| **SF=1 Q1** | 880.91 ms | **535.82 ms** | 573.49 ms | 633.32 ms | **1.64x** (2T) |
| **SF=1 Q6** | 314.99 ms | 340.94 ms | **307.25 ms** | 349.21 ms | 1.03x (4T) |
| **SF=5 (30M rows) Q1** | 5,034.72 ms | 3,950.80 ms | 3,557.44 ms | **3,075.65 ms** | **1.64x** (8T) |
| **SF=5 (30M rows) Q6** | **1,640.06 ms** | 1,715.97 ms | 1,975.27 ms | 1,858.37 ms | 1.00x (1T) |

*(Note: Full SF=10 `lineitem` at 60M rows x 16 columns requires ~9.6 GiB resident memory, exceeding the 7.6 GiB WSL host RAM, so large-scale multi-core scaling was measured at SF=5 = 30M rows.)*

---

## 4. Uncalibrated vs. Calibrated Cost Model (`libopt` + `CalibratedOptimizer`)

Measured via `vec-sql -c ".calibrate_report"` (39 samples across all 9 costed physical operators; see [calibration_report.md](file:///C:/Users/dylan/OneDrive/Desktop/sql-executor/docs/calibration_report.md)):

| Metric | Default `libopt` Weights | Calibrated Weights | Improvement |
|---|---:|---:|---:|
| **Spearman Rank Correlation ($\rho$)** | `0.3721` | **`0.7650`** | **`+0.3929`** |
| **Regression Fit $R^2$** | — | **`0.9910`** | — |

- Default weights assume disk-oriented I/O (`seq_io_cost_per_row = 1.0` vs. `hash_build = 0.15`), ranking `SeqScan(N=1000)` (`1010.00`) as slower than `HashJoin(N=1000)` (`210.00`).
- Calibrated weights fitted via OLS regression accurately model in-memory vectorized latencies and enable `CalibratedOptimizer` memo re-extraction (`--cost-config` / `.load_cost_config`) to flip plan choices (e.g., `SeqScan + Filter` vs. `IndexScan`) deterministically.
