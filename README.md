# Vectorized SQL Execution Engine (`vec-sql`)

A vectorized, morsel-parallel C++20 SQL query execution engine wired to the Cascades-style cost-based optimizer [`sql-optimizer`](https://github.com/dylandizon/sql-optimizer) (`libopt`).

## Key Features
- **Vectorized Execution:** 1,024-row cache-resident `DataChunk`s, 64-byte aligned buffers, `ValidityMask` / `SelectionVector` zero-copy filtering, and German-style 16-byte `StringView`s.
- **SIMD Kernels:** Runtime-dispatched **AVX-512**, **AVX2**, and branchless **Scalar** paths for comparisons, arithmetic, hashing, reductions, and `LIKE` prefix matching.
- **Columnar Storage & Indexing:** 65,536-row `RowGroup`s with min/max/null `ZoneMap` pruning, B+Tree indexes (`IndexScan`), HyperLogLog NDV estimation, and late materialization (`SeqScan` + `Filter` fusion).
- **Full Physical Operator Set:** All 10 `libopt` physical operators (`SeqScan`, `IndexScan`, `Filter`, `Project`, `HashJoin`, `SortMergeJoin`, `NestedLoopJoin`, `HashAggregate`, `StreamAggregate`, `Sort`) with morsel-driven work-stealing parallelism.
- **SQL Frontend & TPC-H:** Recursive-descent SQL parser/binder supporting `JOIN`, `GROUP BY`, `HAVING`, `ORDER BY`, `LIMIT`, `BETWEEN`, `IN`, `CASE WHEN`, `LIKE`, and `IN`-subqueries (**TPC-H Q1, Q3, Q5, Q6, Q9, Q10, Q12, Q14, Q18, Q19**).
- **Observability & Calibration:** `EXPLAIN ANALYZE` operator telemetry, lossless JSON plan dump/replay, `.benchmark tpch`, isolated 9-operator calibration (`--calibrate` / `.calibrate_fit`), and calibrated `CostModel` loading (`--cost-config`).

## Build & Test Instructions

> **Requirements:** C++20 compiler (GCC 13+ or Clang 18+), CMake 3.24+, Ninja (tested on Linux / WSL2 Ubuntu 24.04).

### Configure, Build, and Test All Presets
```bash
# Run ASan+UBSan, TSan, and Release presets
./scripts/check.sh
```
Or on Windows PowerShell (delegates to WSL):
```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\check.ps1
```

### Build a Single Preset (e.g., `release`)
```bash
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```

## Running the CLI (`vec-sql`)

```bash
./build-release/vec-sql
```

Useful CLI flags and dot-commands:
- `--load <dir>`: Load TPC-H `.tbl` files from `<dir>` and analyze statistics.
- `--cost-config <file>`: Load calibrated `CostModel` JSON weights.
- `--calibrate`: Run the 9-operator calibration microbenchmark sweep.
- `-c "<sql-or-dot-cmd>"`: Execute a single command non-interactively.

Interactive dot-commands:
```text
.load <dir>               Load TPC-H .tbl files from directory
.analyze                  Compute statistics and sync optimizer catalog
.explain <sql>            Print logical and physical plans
.explain_analyze <sql>    Execute SQL and print operator-level telemetry
.dump_plan <file> <sql>   Optimize SQL and write physical plan JSON to file
.replay_plan <file>       Load physical plan JSON from file and execute it
.benchmark tpch           Run supported TPC-H queries and print timing table
.calibrate                Run isolated operator calibration microbenchmarks
.calibrate_fit [<file>]   Run calibration, fit CostModel weights, emit JSON
.calibrate_report         Compare default vs. calibrated cost-ranking correlation
.load_cost_config <file>  Load calibrated CostModel JSON into QueryEngine
.threads <N>              Set worker thread count (0 = hardware_concurrency)
```

## Performance Highlights (`release`, `-O3 -march=native`)
- **SIMD Filtering:** Up to **6.33x** (`AVX-512`: `370 ns`) and **5.67x** (`AVX2`: `413 ns`) speedup over branched scalar filtering (`2,343 ns`, 1,024-row chunks). Branchless scalar compaction (M12.1) brings scalar to `1,103 ns` (`2.60x`).
- **Late Materialization:** Fusing `Filter(SeqScan)` speeds up 90%-selectivity `BM_Filter/45` by **1.75x** (`1,243 µs` → `709 µs`) and 50K-row TPC-H **Q6** by **1.47x** (`4.24 ms` → `2.89 ms`).
- **Cost Calibration:** OLS calibration improves `libopt` cost-to-latency Spearman rank correlation from **`0.3721`** to **`0.7650`** (`+0.3929`, `R^2 = 0.9910`).

### SQLite vs. `vec-sql` (50,000 `lineitem` rows, `scripts/demo_compare.py`)
| Query | SQLite (ms) | `vec-sql` (ms) | Speedup |
|---|---:|---:|---:|
| Q1 | 158.76 | 8.61 | **18.44x** |
| Q3 | 129.47 | 5.86 | **22.09x** |
| Q5 | 268.09 | 13.22 | **20.28x** |
| Q6 | 8.26 | 3.07 | **2.69x** |
| Q9 | 100.75 | 73.97 | **1.36x** |
| Q10 | 23.64 | 7.86 | **3.01x** |
| Q12 | 35.31 | 14.07 | **2.51x** |
| Q14 | 12.35 | 3.64 | **3.39x** |
| Q18 | 78.26 | 33.25 | **2.35x** |
| Q19 | 553.98 | 32.59 | **17.00x** |
| **TOTAL** | **1,368.86** | **196.14** | **6.98x** |

### Multi-Core Scaling (`vec_sf_bench`, 1 vs. 8 threads)
| Dataset & Query | 1T | 2T | 4T | 8T | Best Speedup |
|---|---:|---:|---:|---:|---:|
| **SF=1 Q5** (`6M` rows) | 2,541.11 ms | 1,705.82 ms | 796.33 ms | **537.79 ms** | **4.73x** (8T) |
| **SF=1 Q3** (`6M` rows) | 743.69 ms | 555.25 ms | 522.32 ms | **382.07 ms** | **1.95x** (8T) |
| **SF=1 Q1** (`6M` rows) | 880.91 ms | **535.82 ms** | 573.49 ms | 633.32 ms | **1.64x** (2T) |
| **SF=5 Q1** (`30M` rows) | 5,034.72 ms | 3,950.80 ms | 3,557.44 ms | **3,075.65 ms** | **1.64x** (8T) |

*(Full microbenchmark, block-size tuning, and `EXPLAIN ANALYZE` bottleneck details are in [docs/benchmark_report.md](docs/benchmark_report.md).)*

## Benchmarks & Profiling
```bash
# Side-by-side SQLite vs vec-sql comparison (generates sample data automatically)
python3 scripts/demo_compare.py --rows 50000

# Google Benchmark suite (SIMD, Filter, HashJoin, HashAggregate, TPC-H)
./build-release/bench/vec_benchmarks

# Scale-factor SF=1 / SF=5 multi-core scaling harness
./build-release/bench/vec_sf_bench

# Linux perf stat wrapper (skips gracefully when perf counters are unavailable)
./scripts/perf_tpch.sh
```

See [docs/benchmark_report.md](docs/benchmark_report.md), [docs/calibration_report.md](docs/calibration_report.md), and [docs/progress.md](docs/progress.md) for detailed results and architecture notes.
