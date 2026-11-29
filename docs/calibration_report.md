# Cost Model Calibration & Correlation Report

Generated via `vec-sql -c ".calibrate_report"` (`release` preset, 39 operator/plan samples across all 9 costed physical operators: `SeqScan`, `IndexScan`, `Filter`, `HashJoin`, `SortMergeJoin`, `NestedLoopJoin`, `Sort`, `HashAggregate`, `StreamAggregate`).

## Summary Metrics

| Metric | Default `libopt` Weights | Calibrated Weights | Delta |
|---|---:|---:|---:|
| **Spearman Rank Correlation ($\rho$)** | `0.3721` | `0.7650` | **`+0.3929`** |
| **Regression Fit $R^2$** | — | `0.9910` | — |

## Key Observations
- Default `libopt` weights assume disk-oriented I/O costs (`seq_io_cost_per_row = 1.0` vs. `hash_build = 0.15` and `sort_cost_per_cmp = 0.05`), ranking `SeqScan(N=1000)` (`1010.00`) as slower than `HashJoin(N=1000)` (`210.00`) and `Sort(N=1000)` (`498.29`).
- Calibrated weights fitted in nanoseconds via `FitCostWeights` (`cost_fitter.cpp`) accurately reflect in-memory vectorized execution (`SeqScan(N=20000)` at `77,061 ns` vs. `HashJoin(N=20000)` at `4,592,808 ns` and `SortMergeJoin(N=20000)` at `8,080,404 ns`), raising Spearman rank correlation from `0.3721` to `0.7650` (`+0.3929`) with `R^2 = 0.9910`.

## Representative Measurements (`release`)

| Operator / Plan | Measured (ns) | Default Cost | Calibrated Cost |
|---|---:|---:|---:|
| `SeqScan(N=1000)` | 4,091 | 1,010.00 | 2,653.5 |
| `IndexScan(N=1000,sel=0.10)` | 4,910 | 111.00 | 5,649.9 |
| `Filter(N=1000,sel=0.50)` | 10,645 | 20.00 | 15,278.5 |
| `HashAggregate(N=5000)` | 230,871 | 750.16 | 298,191.5 |
| `Sort(N=5000)` | 877,213 | 3,071.93 | 777,945.2 |
| `HashJoin(N=20000)` | 4,592,808 | 4,200.00 | 4,348,364.6 |
| `SortMergeJoin(N=20000)` | 8,080,404 | 1,800.00 | 7,938,386.7 |
| `NestedLoopJoin(N=500)` | 39,327,599 | 5,005.00 | 37,035,670.7 |
