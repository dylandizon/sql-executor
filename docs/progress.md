# Progress Log

## Milestone 1: Project Skeleton & `libopt` Wiring
**Status:** Complete

### Completed
- Created CMake 3.24+ / Ninja build system with `FetchContent` for `sql-optimizer` (`libopt`, pinned to `0c5281c040cfa7f252190b8730531282e725ba00`), GoogleTest (`v1.14.0`), and Google Benchmark (`v1.8.3`).
- Added `CMakePresets.json` with `debug`, `asan-ubsan`, `tsan`, and `release` (`-O3 -march=native`) presets.
- Created modular directory layout: `include/vec/{catalog}`, `src/{storage,vector,expr,exec,sql,catalog,cli}`, `tests/`, and `bench/`.
- Implemented `vec::catalog::FormatPhysicalPlan` using `std::visit` over all 10 `opt::PhysicalOp` variants.
- Added `tests/test_libopt_smoke.cpp` (building `Scan->Filter->Project` and `Join->Aggregate` logical plans and optimizing via `opt::Optimizer::Optimize`) and `bench/bench_smoke.cpp`.
- Added `scripts/check.sh` and `scripts/check.ps1` to configure, build, and test `asan-ubsan`, `tsan`, and `release`.

### Open Issues / Notes
- Native Windows MSVC/Clang toolchains are not on PATH; builds and sanitizers run cleanly in WSL Ubuntu (CMake 3.28.3, Ninja 1.11.1, GCC 13.3.0 / Clang 18.1.3).

---

## Milestone 2: Vectorized Data Model & Memory
**Status:** Complete (pending final verification)

### Completed
- Defined `kVectorSize = 1024`, `kCacheLineAlignment = 64`, `DataType`, `VectorEncoding`, `ScalarValue`, and 16-byte trivially copyable German-style `StringView` (`<= 12` bytes inline, `> 12` bytes pointer + 4-byte inline prefix) in `include/vec/vector/types.hpp`.
- Implemented `AlignedBuffer`, `AllocateAligned`/`DeallocateAligned`, and `ThreadArena` (`std::pmr::monotonic_buffer_resource` + `std::pmr::unsynchronized_pool_resource`) in `include/vec/vector/memory.hpp` and `src/vector/memory.cpp`.
- Implemented `ValidityMask` (64-bit word bitset with `all_valid_` fast path, inline storage up to `kVectorSize`, and `AlignedBuffer` fallback for Row Group sizes) and `SelectionVector` (`uint16_t` indices).
- Implemented `ColumnVector` (`kFlat`, `kConstant`, `kDictionary` encodings, `Reference`, `Slice` with nested composition, `Flatten`, `Compact`, `CopyTo`) and `DataChunk` (`ApplySelection` with composition, `Compact`, `CompactIfSparse`, `Flatten`, `CopyTo`).
- Added unit and randomized property tests in `tests/test_vector_model.cpp`.

---

## Milestone 3: Columnar Storage, Loader, Zone Maps & Statistics
**Status:** Complete (pending final verification)

### Completed
- Implemented `Table`, `RowGroup` (65,536 rows), `ColumnStorage`, `ZoneMap` (min, max, null_count, range pruning), and lossless binary `.col` snapshot save/load in `include/vec/storage/table.hpp` and `src/storage/table.cpp`.
- Implemented `DaysFromCivil`/`CivilFromDays` date folding (`DATE` -> `INT64` epoch days) and `DECIMAL` parsing (`FLOAT64` default or scaled `INT64` via `VEC_SQL_DECIMAL_AS_INT64`) in `include/vec/storage/types_util.hpp`.
- Implemented parallel pipe-delimited `.tbl` and `.csv` loader plus all 8 TPC-H schemas (`nation`, `region`, `part`, `supplier`, `partsupp`, `customer`, `orders`, `lineitem`) in `include/vec/storage/loader.hpp` and `src/storage/loader.cpp`.
- Implemented `AnalyzeTable` and `HyperLogLog` (12-bit precision, exact set up to 16,384 distinct values, HLL++ above) in `include/vec/storage/stats.hpp` and `src/storage/stats.cpp`.
- Implemented `vec::catalog::Catalog` with `TableHandle`/`ColumnHandle`/`IndexHandle` <-> `opt::TableId`/`opt::ColumnId`/`opt::IndexId` bidirectional mappings and `SyncToOptimizer()` in `include/vec/catalog/catalog.hpp` and `src/catalog/catalog.cpp`.
- Added unit tests in `tests/test_storage_catalog.cpp`.

### Open Issues / Notes
- `tpch-dbgen` and `duckdb` binaries are not preinstalled in WSL Ubuntu (`python3` + `sqlite3` 3.45.1 are available); loader/stats tests use generated TPC-H `.tbl` files. SF=0.01/0.1 `dbgen` oracle verification will be hooked up when `dbgen` data is generated/provided.

---

## Milestone 4: SIMD Expression Engine
**Status:** Complete

### Completed
- Implemented `simd_ops.hpp` / `simd_ops.cpp` with Scalar, AVX2, and AVX-512 backends plus runtime CPUID dispatch (`DetectCpuBackend`, `ActiveBackend`, `SetForcedBackend`).
- Implemented branchless `SelectionVector` compaction (`kMask4Table`) for `INT64`/`FLOAT64` comparisons, SIMD `+ - * /` arithmetic, bit-identical Murmur3-style 64-bit hashing, and `SUM`/`MIN`/`MAX`/`COUNT` reductions.
- Implemented `CompiledExpr` and `ExprEvaluator` (`Evaluate` and `EvaluateFilter`) supporting `ColumnRefExpr`, `LiteralExpr`, `ComparisonExpr`, `LogicalBoolExpr` (3-valued SQL logic), `BinaryArithExpr` (with null-mask propagation and `INT64`->`FLOAT64` promotion), and `IsNullExpr`.
- Added randomized differential tests in `tests/test_simd_expr.cpp` and Google Benchmark microbenchmarks (`Scalar` vs `AVX2` vs `AVX-512`) in `bench/bench_simd.cpp`.

### Benchmark Notes (Release `-O3 -march=native`, 1,024-row chunks)
- `BM_FilterCompareInt64`: Scalar `2343 ns` -> AVX2 `413 ns` (**5.67x** speedup), AVX-512 `370 ns` (**6.33x** speedup).
- `BM_ProjectArithFloat64`: Scalar `324 ns`, AVX2 `336 ns`, AVX-512 `212 ns` (**1.53x** over scalar). Note: under `-O3 -march=native`, GCC auto-vectorizes the `ArithFloat64_Scalar` loop with AVX-512/AVX2 instructions, so the "Scalar" baseline in release builds is already compiler-vectorized.
- `BM_HashInt64`: Scalar `790 ns`, AVX2 `1132 ns` (32-bit `mul_epu32` emulation), AVX-512 `575 ns` (**1.37x** via native `_mm512_mullo_epi64`).

---

## Milestone 5: Push-Based Operators & Plan Lowering
**Status:** Complete (pending final verification)

### Completed
- Implemented push-based `SourceOperator`, `PushOperator`, `SinkOperator`, `ResultCollectorSink` (with `LIMIT`), `Pipeline`, and single-threaded `PipelineExecutor` in `include/vec/exec/pipeline.hpp` and `src/exec/pipeline.cpp`.
- Implemented `SeqScanSource` (with projection pushdown and `ZoneMap` row-group pruning), `FilterOperator`, `ProjectOperator` (pass-through and expression modes), `HashAggregateSink`, `StreamAggregateSink`, and `SortSink` in `include/vec/exec/operators.hpp` and `src/exec/operators.cpp`.
- Implemented `PlanLowerer` (`std::visit` over `opt::PhysicalOp`, fusing `Filter->SeqScan` zone-map predicates), `ExecutePlan`, and `ExplainPlan` in `include/vec/exec/plan_lowering.hpp` and `src/exec/plan_lowering.cpp`.
- Added end-to-end tests through `libopt` in `tests/test_pipeline_exec.cpp`.

---

## Milestone 6: SQL Frontend (Lexer, Parser, Binder) & TPC-H Q6/Q1
**Status:** Complete

### Completed
- Implemented SQL `Tokenize` lexer (`include/vec/sql/lexer.hpp`, `src/sql/lexer.cpp`), AST (`include/vec/sql/ast.hpp`), and recursive-descent `Parser` (`include/vec/sql/parser.hpp`, `src/sql/parser.cpp`) supporting `SELECT`, `FROM`, `WHERE`, `GROUP BY`, `HAVING`, `ORDER BY`, `LIMIT`, aliases, `BETWEEN`, `IN`, `IS [NOT] NULL`, `DATE`, `INTERVAL`, and aggregates.
- Implemented `Binder` (`include/vec/sql/binder.hpp`, `src/sql/binder.cpp`) with `Catalog` resolution, `DATE`/`INTERVAL` folding, `BETWEEN`/`IN`/`NOT` desugaring, pre-aggregate expression extraction (`pre_agg_exprs`), post-aggregate `HAVING`, and `PropertySet` (`sort_order`) emission.
- Implemented `QueryEngine` (`include/vec/sql/engine.hpp`, `src/sql/engine.cpp`) and extended `vec-sql` CLI (`src/cli/main.cpp`) with `.load`, `.analyze`, `.explain`, `.tables`, `--load`, `-c`, and ASCII table output.
- Added `tests/test_sql_frontend.cpp` (testing desugaring, **TPC-H Q6**, and **TPC-H Q1**) and reusable differential oracle harness `tests/oracle/tpch_oracle.py`.

---

## Milestone 7: Joins & B+-Tree Index (Full 10-Operator Coverage)
**Status:** Complete

### Completed
- Implemented in-memory `BPlusTree` (`include/vec/storage/btree.hpp`, `src/storage/btree.cpp`) with point/range lookups and integrated index building into `vec::catalog::Catalog`.
- Implemented `IndexScanSource` (with `pushed_predicate` and late materialization), `HashJoinBuildSink` / `HashJoinSource` (power-of-two flat hash table with Fibonacci hashing, `INNER`/`LEFT`), `SortMergeJoinSource` (with duplicate-run handling, `INNER`/`LEFT`), `NestedLoopJoinSource` (`INNER`/`LEFT`), and `PipelineSourceAdapter` in `include/vec/exec/join_operators.hpp` and `src/exec/join_operators.cpp`.
- Completed `std::visit` lowering for all 10 `opt::PhysicalOp` variants in `src/exec/plan_lowering.cpp`.
- Extended SQL Lexer/Parser/Binder (`ast.hpp`, `lexer.*`, `parser.cpp`, `binder.*`) with multi-table `JOIN ... ON`, comma-joins, `CASE WHEN`, and `LIKE`.
- Added forced-plan equivalence tests (`HashJoin` vs `SortMergeJoin` vs `NestedLoopJoin`, `SeqScan` vs `IndexScan`) and **TPC-H Q3, Q5, Q10, Q14** end-to-end tests in `tests/test_joins_tpch.cpp`.

---

## Milestone 8 (8.1 & 8.2): Morsel-Driven Parallelism
**Status:** Complete

### Completed
- **8.1:** Implemented `ThreadPool` (`include/vec/exec/thread_pool.hpp`, `src/exec/thread_pool.cpp`), morsel-driven `SeqScanSource` (16,384-row atomic morsels across RowGroups), `Clone()` on `FilterOperator`/`ProjectOperator`, `CreateLocalSink()`/`MergeLocalSink()` on `SinkOperator`s, and parallel `PipelineExecutor::Execute(..., num_threads)` with `ThreadArena::Current().Reset()` cleanup per worker.
- **8.2:** Implemented thread-local `HashAggregateSink` with parallel merge, parallel `HashJoinBuildSink` + lock-free parallel `HashJoinSource` probe (via `PipelineSourceAdapter::CreateWorkerSource`), parallel `SortSink` (local sort + `std::inplace_merge`), `ResultCollectorSink` parallel merge, `QueryEngine::SetNumThreads`, and `.threads <N>` CLI command.
- Added multi-thread (1, 2, 4, 8 threads) TSan-verified tests covering Q1, Q3, Q5, Q6, Q10, Q14, and 2-way joins in `tests/test_parallel_exec.cpp`.
- Added `bench/bench_parallel.cpp` (`BM_ParallelQ6`, `BM_ParallelQ1` on 2M `lineitem` rows).

### Multi-Core Scaling Notes (Release `-O3 -march=native`, 2M rows, 4C/8T CPU)
- `BM_ParallelQ1`: 1T `247.7 ms` -> 2T `133.9 ms` (**1.85x**), 4T `124.7 ms` (**1.99x**), 8T `126.3 ms`.
- `BM_ParallelQ6`: 1T `126.8 ms` -> 2T `123.7 ms`, 4T `122.7 ms`, 8T `131.9 ms`.
- **Shortfall Analysis (<4x at 8T):** The host CPU has 4 physical cores (8 SMT threads) sharing L3/memory bandwidth; additionally, per-row `std::vector<ScalarValue>` allocation in `HashAggregateSink::Consume` and eager `CopyTo` in `FilterOperator::Execute` create allocator/bandwidth contention at >2 threads. These hot paths are targeted for optimization in Milestone 12.

---

## Milestone 9: Extended SQL & TPC-H Tier 3
**Status:** Complete

### Completed
- Implemented `CompiledLikePattern` and `FilterLikeColumn` (`include/vec/expr/like_ops.hpp`, `src/expr/like_ops.cpp`) with fast inline 4-byte prefix matching for `abc%`, suffix `%abc`, contains `%abc%`, and general `%`/`_` wildcards.
- Extended AST, Lexer, and Parser with `EXTRACT(YEAR|MONTH|DAY FROM ...)`, multi-branch `CASE WHEN ... THEN ... ELSE ... END`, `IN (SELECT ...)`, and derived tables `FROM (SELECT ...) AS alias`.
- Implemented engine-side rewrites in `Binder` (`src/sql/binder.cpp`), `CustomFilterOperator` (`operators.*`), and `FallbackAggregate` (`plan_lowering.*`) so `libopt` remains unmodified:
  - Derived-table flattening (`FlattenDerivedFrom`) for Q9.
  - Uncorrelated `IN (SELECT ...)` execution + O(1) hash-set `PostJoinFilter` for Q18.
  - `LIKE` predicates in `WHERE` via `PostJoinFilter` for Q9.
  - Common equi-join factor extraction across `OR` branches for Q19 (`p_partkey = l_partkey` -> `HashJoin`).
  - General `CASE WHEN` and `EXTRACT` in `pre_agg_exprs` for Q9 & Q12, plus `FallbackAggregate` when `GROUP BY` uses computed expressions (`EXTRACT(YEAR FROM o_orderdate)`) without `opt::Catalog` column IDs.
- Added `LikeOpsTest` and `TpchTier3Test.Q9Q12Q18Q19EndToEnd` (running at 4 threads) in `tests/test_tpch_tier3.cpp`.

---

## Milestone 10.1: Operator Telemetry & `EXPLAIN ANALYZE`
**Status:** Complete

### Completed
- Added `OperatorMetrics`, `PlanProfile`, and `FormatExplainAnalyze` in `include/vec/exec/telemetry.hpp` using lock-free `std::atomic<uint64_t>` counters shared across worker clones.
- Instrumented `PipelineExecutor`, `SeqScanSource` (morsels processed & row groups skipped), `FilterOperator`, `ProjectOperator`, `CustomFilterOperator`, `HashJoinSource`, and `LazySinkSource` (`HashAggregate` / `StreamAggregate` / `Sort` emitted rows).
- Added `QueryEngine::ExplainAnalyzeSql(sql)` and `tests/test_telemetry.cpp` verifying `EXPLAIN ANALYZE` output at 1 and 4 threads.

---

## Milestone 10.2: JSON Plan Serialization & Replay
**Status:** Complete

### Completed
- Implemented `SerializePhysicalPlanJson` and `DeserializePhysicalPlanJson` (`include/vec/exec/plan_serializer.hpp`, `src/exec/plan_serializer.cpp`) supporting all 10 `opt::PhysicalOp` variants, all `opt::ScalarExpr` nodes, `AggExpr`, `SortKey`, `output_names`, and `limit`.
- Added `QueryEngine::DumpPlanJson` and `QueryEngine::ExecutePlanJson` (`include/vec/sql/engine.hpp`, `src/sql/engine.cpp`) for deterministic plan replay isolated from optimizer latency.
- Added lossless round-trip and SQL replay tests in `tests/test_plan_serializer.cpp`.

---

## Milestone 10.3: Full CLI (`.explain_analyze`, `.benchmark tpch`, `.dump_plan`, `.replay_plan`)
**Status:** Complete

### Completed
- Implemented `GetTpchQueries`, `RunTpchBenchmark`, and `FormatTpchBenchmarkTable` (`include/vec/sql/tpch_benchmark.hpp`, `src/sql/tpch_benchmark.cpp`) covering Q1, Q3, Q5, Q6, Q9, Q10, Q12, Q14, Q18, and Q19 with finite-output validation and aligned timing/sample output.
- Extracted `CliRunner` (`include/vec/cli/cli_runner.hpp`, `src/cli/cli_runner.cpp`) and updated `vec-sql` (`src/cli/main.cpp`) with `.explain_analyze <sql>`, `.benchmark tpch`, `.dump_plan <file> <sql>`, and `.replay_plan <file>`.
- Added end-to-end CLI and TPC-H benchmark tests in `tests/test_cli_benchmark.cpp` (`51/51` CTest tests passing across `asan-ubsan`, `tsan`, and `release`).

---

## Milestone 10.4: Google Benchmark Suite & `perf stat` Scripts
**Status:** Complete

### Completed
- Added Google Benchmark suite in `bench/bench_operators.cpp` (`bench/CMakeLists.txt`) covering `BM_Filter` (10%/50%/90% selectivity), `BM_HashJoin` (1/4 threads), `BM_HashAggregate` (1/4 threads), and `BM_TpchQuery` across all 10 supported TPC-H queries (`Q1`–`Q19`).
- Added `scripts/perf_tpch.sh` to run `perf stat` (`cycles`, `instructions`, `L1-dcache-loads`, `L1-dcache-load-misses`, `LLC-loads`, `LLC-load-misses`, `branches`, `branch-misses`) on Linux and skip gracefully when `perf` or hardware counters are unavailable.
- Verified `vec_benchmarks` execution in `release` mode and confirmed `51/51` CTest tests pass across `asan-ubsan`, `tsan`, and `release`.

---

## Milestone 11.1: Isolated Operator Microbenchmark Suite (`calibrate` Harness)
**Status:** Complete

### Completed
- Implemented `RunCalibrationSweep` and `FormatCalibrationTable` (`include/vec/calib/calibrator.hpp`, `src/calib/calibrator.cpp`) sweeping all 9 costed physical operators (`SeqScan`, `IndexScan`, `Filter`, `HashJoin`, `SortMergeJoin`, `NestedLoopJoin`, `Sort`, `HashAggregate`, `StreamAggregate`) across varying cardinalities and selectivities using `PlanProfile` / `OperatorMetrics` telemetry.
- Wired `--calibrate` and `.calibrate` into `vec-sql` (`src/cli/main.cpp`, `src/cli/cli_runner.cpp`).
- Added unit tests in `tests/test_calibration.cpp` (`CalibrationTest.All9OperatorsSweepProducesStructuredSamples` and `CalibrationTest.CliDotCalibrateCommand`), passing in `release` and `asan-ubsan`.

---

## Milestone 11.2: Regression Fitting & `CostModel` Config Emission
**Status:** Complete

### Completed
- Implemented `CostWeights`, `FitCostWeights`, `PredictSampleCost`, `SerializeCostWeightsJson`, and `DeserializeCostWeightsJson` (`include/vec/calib/cost_fitter.hpp`, `src/calib/cost_fitter.cpp`) using ordinary least-squares regression aligned with `libopt`'s 11 `CostModel` parameters.
- Wired `.calibrate_fit [<file>]` into `CliRunner` (`src/cli/cli_runner.cpp`) to sweep, fit, and emit JSON `CostModel` configs.
- Added unit tests in `tests/test_cost_fitter.cpp` (`CostFitterTest.SyntheticExactLinearRecovery`, `CostFitterTest.LiveCalibrationSweepAndJsonRoundTrip`, `CostFitterTest.CliCalibrateFitWritesJsonFile`), passing in `release` and `asan-ubsan`.

---

## Milestone 11.3: `libopt` Calibrated Weight Loading & CLI Integration
**Status:** Complete

### Completed
- Implemented `EstimateLocalCostWithWeights` and `OptimizeWithWeights` (`include/vec/calib/calibrated_optimizer.hpp`, `src/calib/calibrated_optimizer.cpp`) to re-extract minimum-cost physical plans from `opt::Memo` under calibrated `CostWeights` (disabling premature default-cost pruning during exploration).
- Added `SetCostWeights`, `ClearCostWeights`, `LoadCostConfig`, and `GetCostWeights` to `QueryEngine` (`include/vec/sql/engine.hpp`, `src/sql/engine.cpp`) and wired `.load_cost_config <file>` / `--cost-config <file>` into `CliRunner` and `vec-sql` (`src/cli/cli_runner.cpp`, `src/cli/main.cpp`).
- Added integration tests in `tests/test_cost_loading.cpp` (`CostLoadingTest.CalibratedWeightsChangeOptimizerPlanCostAndChoice`, `CostLoadingTest.QueryEngineAndCliLoadCostConfigEndToEnd`), passing in `release` and `asan-ubsan`.

---

## Milestone 11.4: Cost-Ranking Correlation Report & Verification
**Status:** Complete

### Completed
- Implemented `SpearmanRankCorrelation`, `EvaluateCostCorrelation`, and `FormatCorrelationReport` (`include/vec/calib/correlation.hpp`, `src/calib/correlation.cpp`) and wired `.calibrate_report` into `CliRunner` (`src/cli/cli_runner.cpp`).
- Recorded measured cost-ranking correlation results in `docs/calibration_report.md` (Spearman $\rho$ improved from `0.3721` to `0.7650`, `+0.3929`, with fit $R^2 = 0.9910$).
- Added unit tests in `tests/test_cost_correlation.cpp` (`CostCorrelationTest.SpearmanRankCorrelationExact`, `CostCorrelationTest.CalibratedSpearmanImprovesOverDefault`, `CostCorrelationTest.CliCalibrateReportCommand`).
- Verified `61/61` CTest tests pass across `asan-ubsan`, `tsan`, and `release`.

---

## Milestone 12.1: Hot-Path Kernel Optimization (Prefetching & Branchless Compaction)
**Status:** Complete

### Completed
- Replaced data-dependent branches in `FilterCompareInt64_Scalar`, `FilterCompareInt64Const_Scalar`, `FilterCompareFloat64_Scalar`, and `FilterCompareFloat64Const_Scalar` (`src/expr/simd_ops.cpp`) with branchless selection compaction (`out_sel[out_cnt] = idx; out_cnt += static_cast<size_t>(match);`).
- Added a branchless typed gather fast-path in `ColumnVector::Compact` (`src/vector/column_vector.cpp`) when `validity_.IsAllValid()` is true (`uint64_t` / `StringView` / `uint8_t`).
- Added batched chunk-row hashing (`ComputeChunkRowHash`), zero-allocation probing (`ProbeChunkRowWithHash`), and lookahead `__builtin_prefetch` (`PrefetchSlot`) in `HashJoinBuildSink` / `HashJoinSource::NextChunk` (`include/vec/exec/join_operators.hpp`, `src/exec/join_operators.cpp`).
- Verified `61/61` CTest tests pass in `release`; `BM_FilterCompareInt64/0` improved from `2864 ns` (`357.5 M/s`) to `1103 ns` (`1.01 G/s`, `2.6x` speedup), `BM_Filter/5` from `682 us` to `445 us`, and `BM_Filter/25` from `899 us` to `643 us`.

---

## Milestone 12.2: Late Materialization & Block-Size (`VECTOR_SIZE` / Row-Group) Tuning
**Status:** Complete

### Completed
- Implemented `RowGroup::ReadSelectedColumn` (`include/vec/storage/table.hpp`, `src/storage/table.cpp`) with typed gather fast-paths and NULL-validity preservation.
- Added `SeqScanSource::SetLateMaterializationFilter` (`include/vec/exec/operators.hpp`, `src/exec/operators.cpp`) and fused `Filter(SeqScan)` in `PlanLowerer` (`src/exec/plan_lowering.cpp`) to read predicate columns first and materialize payload columns only for matching rows while preserving `PlanProfile` telemetry.
- Made `kVectorSize` (`VEC_VECTOR_SIZE`, default `1024`) and `kRowGroupSize` (`VEC_ROW_GROUP_SIZE`, default `65536`) configurable via CMake/compiler definitions and benchmarked `1024` vs. `2048` in `release`:
  - Late materialization (`1024` / `65536`): `BM_Filter/45` improved from `1243 us` to `709 us` (`1.75x`), `Q1` from `9.12 ms` to `7.11 ms` (`1.28x`), and `Q6` from `4.24 ms` to `2.89 ms` (`1.47x`).
  - `VEC_VECTOR_SIZE=2048` regressed (`BM_Filter/25`: `619 us` -> `1132 us`, `Q1`: `7.11 ms` -> `11.79 ms`) due to spilling the 48 KiB L1D cache; kept `kVectorSize=1024` and `kRowGroupSize=65536`.
- Added unit tests in `tests/test_late_materialization.cpp`; verified `63/63` CTest tests pass in `release` and `LateMaterializationTest` passes in `release` and `asan-ubsan`.

---

## Milestone 12.3: TPC-H SF=1 Single-Core Targets & SF=10 Multi-Core Scaling
**Status:** Complete

### Completed
- Added `bench/bench_tpch_sf.cpp` (`vec_sf_bench` in `bench/CMakeLists.txt`) to measure SF=1 single-core targets (`6M` `lineitem`, `1.5M` `orders`, `150K` `customer`, `10K` `supplier`) and multi-core scaling (`1`, `2`, `4`, `8` threads) at SF=1 and SF=5 (`30M` `lineitem` rows; full SF=10 at `60M` rows x 16 cols requires ~9.6 GiB RAM, exceeding the 7.6 GiB WSL host RAM).
- **SF=1 Single-Core Results & `EXPLAIN ANALYZE` Evidence (`release`):**
  - **Q6:** `378.56 ms` (target `< 25 ms` — MISS). Bottleneck: `Filter` 5-way `AND` tree (`442.73 ms` in `EXPLAIN ANALYZE`, recursive expression evaluation instead of chained `SelectionVector` short-circuiting; cyclic synthetic dates give `rg_skipped=0`).
  - **Q1:** `927.82 ms` (target `< 80 ms` — MISS). Bottleneck: `HashAggregate` (`650.91 ms` / 73% of runtime due to per-row `ScalarValue` vector key hashing/map lookup vs. flat open-addressed table).
  - **Q3:** `747.03 ms` (target `< 150 ms` — MISS). Bottleneck: `HashJoin` (`301.25 ms` on 3.9M probe x 161K build via `ScalarValue` row materialization) + `HashAggregate` (`85.17 ms`) + `Sort` (`49.79 ms`).
  - **Q5:** `2656.29 ms` (target `< 150 ms` — MISS). Bottleneck: default uncalibrated `libopt` join order probes 6M `lineitem` against `supplier` (`1.2M` intermediate rows) before `orders`, plus `HashJoin` row-by-row `ScalarValue` copying (`792.00 ms` in top join).
- **Multi-Core Scaling (`1T / 2T / 4T / 8T`):**
  - **SF=1 Q5:** `2541.11 ms` -> `1705.82 ms` -> `796.33 ms` -> **`537.79 ms`** (`4.73x` speedup on 8T).
  - **SF=1 Q3:** `743.69 ms` -> `555.25 ms` -> `522.32 ms` -> **`382.07 ms`** (`1.95x` speedup on 8T).
  - **SF=1 Q1:** `880.91 ms` -> **`535.82 ms`** (`2T`, `1.64x`) -> `573.49 ms` (`4T`) -> `633.32 ms` (`8T`).
  - **SF=1 Q6:** `314.99 ms` -> `340.94 ms` -> `307.25 ms` -> `349.21 ms` (memory-bandwidth bound).
  - **SF=5 (30M rows) Q1:** `5034.72 ms` -> `3950.80 ms` -> `3557.44 ms` -> **`3075.65 ms`** (`1.64x` speedup on 8T).
  - **SF=5 (30M rows) Q6:** `1640.06 ms` -> `1715.97 ms` -> `1975.27 ms` -> `1858.37 ms`.

---

## Milestone 12.4: Final Benchmark Report, `README.md` & Full Sanitizer Sign-Off
**Status:** Complete

### Completed
- Published `docs/benchmark_report.md` covering Scalar vs. SIMD kernels, M12.1/M12.2 hot-path and late-materialization speedups, `VEC_VECTOR_SIZE` tuning (`1024` vs. `2048`), SF=1 single-core targets with `EXPLAIN ANALYZE` bottleneck evidence, 1 vs. N-core scaling (SF=1 & SF=5), and uncalibrated vs. calibrated `libopt` cost rankings (`Spearman: 0.3721 -> 0.7650`, `R^2 = 0.9910`).
- Published `README.md` with architecture summary, build/test instructions (`./scripts/check.sh` / `.\scripts\check.ps1`), CLI flags and dot-commands, and benchmark/profiling commands.
- Verified final pass across `asan-ubsan`, `tsan`, and `release` presets: **63/63** CTest tests passed cleanly.
