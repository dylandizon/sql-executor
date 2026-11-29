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

## Benchmarks & Profiling
```bash
# Google Benchmark suite (SIMD, Filter, HashJoin, HashAggregate, TPC-H)
./build-release/bench/vec_benchmarks

# Scale-factor SF=1 / SF=5 multi-core scaling harness
./build-release/bench/vec_sf_bench

# Linux perf stat wrapper (skips gracefully when perf counters are unavailable)
./scripts/perf_tpch.sh
```

See [docs/benchmark_report.md](docs/benchmark_report.md), [docs/calibration_report.md](docs/calibration_report.md), and [docs/progress.md](docs/progress.md) for detailed results and architecture notes.
