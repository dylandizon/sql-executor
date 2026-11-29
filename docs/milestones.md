# Milestones: Vectorized C++20 SQL Query Execution Engine

Derived from [prd.md](prd.md). Each milestone is a self-contained work package sized for one long autonomous agent session. That means roughly 1,500–4,000 LOC plus tests, with a verifiable exit gate. Milestones run in order. Each one must leave the build green (including ASan/UBSan) before the next starts.

**Conventions for every milestone**
- Add unit tests (GoogleTest) for all new code.
- Keep the build warning-free and the previous milestones' tests passing.
- Update `docs/progress.md` with what was done, open issues and deviations from the PRD.
- Keep the scalar fallback bit-identical to the SIMD path once SIMD exists (M4 onward).

---

## M1: Project Skeleton & `libopt` Wiring
**Scope**
- CMake 3.24+ and Ninja project. `FetchContent` for `sql-optimizer` (pinned), GoogleTest and Google Benchmark.
- Sanitizer presets: `asan-ubsan`, `tsan`, `release` (`-O3 -march=native`).
- Directory layout: `src/{storage,vector,expr,exec,sql,catalog,cli}`, `tests/`, `bench/`.
- A smoke test that builds an `opt::LogicalPlanNodePtr` by hand and calls `opt::Optimizer::Optimize`.
- CI script (or `scripts/check.ps1/.sh`) that runs build, tests and sanitizers.

**Exit gate:** Clean configure and build on all presets. The smoke test prints an optimized physical plan.

## M2: Vectorized Data Model & Memory
**Scope**
- `VECTOR_SIZE` constant, `ValidityMask`, `SelectionVector` (`uint16_t`), `ColumnVector` (FLAT/CONSTANT/DICTIONARY) with 64-byte-aligned buffers, and `StringView` (16-byte German-style).
- `DataChunk`, flatten/slice/copy utilities, and selection-vector compaction.
- `std::pmr` arena helpers (per-thread monotonic and pool resources).

**Exit gate:** Property and unit tests for every type and encoding, including null handling and alignment. Clean under ASan/UBSan.

## M3: Columnar Storage, Loader, Zone Maps & Statistics
**Scope**
- `Table` made of Row Groups (65,536 rows), with per-column buffers, validity bitmaps and zone maps (min, max, null_count).
- Parallel `.tbl` (pipe-delimited) and CSV loader, with TPC-H schemas for all 8 tables.
- Types: INT64, FLOAT64, STRING, BOOL. DATE becomes epoch days. DECIMAL becomes FLOAT64 or scaled INT64 behind a build flag.
- `ANALYZE`: exact `row_count`, `min`, `max` and `ndv` (exact set for small columns, HyperLogLog++ for large ones).
- Optional binary `.col` snapshot save and load.
- `Catalog` with bidirectional `TableHandle`/`ColumnHandle`/`IndexHandle` mapping to `opt::TableId`/`ColumnId`/`IndexId`, synced into `opt::Catalog`.

**Exit gate:** Load TPC-H SF=0.01 and SF=0.1 (generated with `dbgen`). Row counts and stats match DuckDB or SQLite. Snapshot round-trip is lossless.

## M4: SIMD Expression Engine
**Scope**
- Internal `simd_ops.hpp` (or Highway) with AVX2, AVX-512 and scalar backends, plus runtime CPUID dispatch.
- Kernels:
  - Comparisons that produce selection vectors, using branchless compaction.
  - Arithmetic `+ - * /` with null-mask propagation.
  - 64-bit hashing.
  - `SUM`/`MIN`/`MAX`/`COUNT` reductions.
- Compile `opt::ScalarExpr` into a flat evaluation tree. Support comparisons, AND/OR, IS_NULL, and arithmetic over column vectors and literals.
- Google Benchmark microbenchmarks that compare SIMD with scalar.

**Exit gate:** SIMD and scalar results are bit-identical on randomized differential tests. Filter and Project show a 2.5x or greater speedup on AVX2 hardware, or the shortfall is documented.

## M5: Push-Based Operators & Plan Lowering (Scan, Filter, Project, Aggregate, Sort)
**Scope**
- Push-based `Operator` / `Source` / `Sink` interfaces and a single-threaded pipeline runner.
- `SeqScan` with projection pushdown and zone-map pruning, `Filter`, `Project`, `HashAggregate` (COUNT/SUM/MIN/MAX/AVG), `StreamAggregate`, `Sort` (normalized keys), and a `Limit` wrapper.
- `std::visit` lowering from `opt::PhysicalPlanNodePtr` to a pipeline DAG for these operators.
- `EXPLAIN`: logical and physical plan with estimated rows and cost.

**Exit gate:** Hand-built logical plans run end-to-end through `libopt` to results. Results match a reference computed in the tests. Clean under ASan/UBSan.

## M6: SQL Frontend (Lexer, Parser, Binder) for Single-Table Queries
**Scope**
- Lexer and recursive-descent parser: `SELECT`, `FROM`, `WHERE`, `GROUP BY`, `HAVING`, `ORDER BY`, `LIMIT`, aliases, and expressions.
- Binder: name resolution against the `Catalog`, type checking and implicit casts, producing `opt::LogicalPlanNodePtr` plus root `PropertySet`.
- Desugaring: `BETWEEN`, `IN`, `DATE`/`INTERVAL` folding, `HAVING` as a post-aggregate filter, and `LIMIT` as a wrapper.
- A minimal `vec-sql` CLI with `.load`, `.analyze`, `.explain` and plain SQL execution.

**Exit gate (Phase 2 gate):** TPC-H **Q6 and Q1** match the DuckDB oracle at SF=0.1 and SF=1. The differential test harness (`tests/oracle/`) is reusable. ASan/UBSan clean.

## M7: Joins & B+-Tree Index (Full 10-Operator Coverage)
**Scope**
- `HashJoin` (INNER/LEFT) with a pre-sized flat hash table (power-of-two capacity, Fibonacci hashing), vectorized build and probe, and matched-bitmask tracking for LEFT joins.
- `SortMergeJoin` (INNER/LEFT) with duplicate-run handling.
- `NestedLoopJoin` (INNER/LEFT) with arbitrary predicates.
- In-memory B+-Tree (point and range lookups) and `IndexScan` with `pushed_predicate` and late materialization.
- Complete `std::visit` lowering for all 10 operators, and enforcement of `SortOrder` properties.
- Multi-table `JOIN ... ON` and comma-join binding.

**Exit gate:** A forced-plan equivalence suite proves that HashJoin, SortMergeJoin and NestedLoopJoin agree, that HashAggregate and StreamAggregate agree, and that SeqScan and IndexScan agree. TPC-H **Q3, Q5, Q10 and Q14** match the oracle (the `CASE` in Q14 may use an interim post-projection path).

## M8: Morsel-Driven Parallelism
**Scope**
- Thread pool, morsel scheduler, and pipeline decomposition at breakers (join build, aggregate, sort).
- Thread-local partitioned `HashAggregate` with parallel merge, parallel `HashJoin` build and probe, parallel sort or merge, and per-thread `pmr` arenas.
- Deterministic output when `ORDER BY` is present.
- Thread-count configuration (`.threads N`).

**Exit gate:** All earlier TPC-H queries produce identical results at 1, 2, 4 and 8 threads. TSan clean. Scaling above 4x at 8 threads on SF=1 (SF=10 if memory allows), or the shortfall is documented.

## M9: Extended SQL & TPC-H Tier 3
**Scope**
- `CASE WHEN`, `LIKE` (prefix, suffix, contains and general, with SIMD-assisted prefix matching), `IN`/`OR` handling, and subqueries where required.
- Add them either as minimal additive `ScalarExpr` nodes (a documented change to `libopt`) or as a post-optimizer pass, as the PRD allows.
- Queries **Q9, Q12, Q18, Q19**.
- If `libopt` cannot represent a required construct, fall back to an engine-side rewrite and record it in `docs/progress.md`.

**Exit gate:** Q9, Q12, Q18 and Q19 match the oracle at SF=0.1 and SF=1. TSan, ASan and UBSan are clean.

## M10: Observability — `EXPLAIN ANALYZE`, CLI & Benchmark Suite
Split into four sub-milestones (M10.1–M10.4):

### M10.1: Operator Telemetry & `EXPLAIN ANALYZE`
- Per-operator execution metrics (`actual_rows`, `wall_time_ns`, `simd_backend`, `morsels_processed`, `row_groups_skipped`) collected thread-safely across `PipelineExecutor`.
- `QueryEngine::ExplainAnalyzeSql(sql)` printing the physical plan annotated with estimated vs. actual rows, wall time, SIMD/scalar path, and morsel stats.
- **Exit gate:** Unit tests verify `EXPLAIN ANALYZE` row counts and timings at 1 and 4 threads under ASan/UBSan and TSan.

### M10.2: JSON Plan Serialization & Replay
- JSON serializer/deserializer (`nlohmann::json`) for `opt::PhysicalPlanNodePtr` (all 10 `PhysicalOp` variants, `ScalarExpr`, `AggExpr`, `SortKey`).
- `QueryEngine::DumpPlanJson(sql)` and `QueryEngine::ExecutePlanJson(json_str)` for deterministic plan replay isolated from optimizer latency.
- **Exit gate:** Lossless JSON plan round-trip tests pass and replayed plans produce identical results.

### M10.3: Full CLI (`.explain_analyze`, `.benchmark tpch`, `.dump_plan`, `.replay_plan`)
- Extend `vec-sql` with `.explain_analyze <sql>`, `.benchmark tpch` (runs Q1, Q3, Q5, Q6, Q9, Q10, Q12, Q14, Q18, Q19 and prints a validated results/timing table), `.dump_plan <file> <sql>`, and `.replay_plan <file>`.
- **Exit gate:** `.benchmark tpch` runs every supported query and prints a validated results table; CLI plan dump/replay works end-to-end.

### M10.4: Google Benchmark Suite & `perf stat` Scripts
- Google Benchmark suite covering `Filter`, `HashJoin`, `HashAggregate`, and full TPC-H queries.
- `scripts/perf_tpch.sh` running `perf stat` (IPC, L1/LLC cache misses, branch mispredictions) on Linux (skipped elsewhere).
- **Exit gate:** Benchmark suite compiles and runs cleanly; all presets (`asan-ubsan`, `tsan`, `release`) pass.

## M11: Cost Calibration Harness
Split into four sub-milestones (M11.1–M11.4):

### M11.1: Isolated Operator Microbenchmark Suite (`calibrate` Harness)
- `calibrate` CLI mode (`--calibrate` / `.calibrate`): isolated microbenchmarks for `SeqScan`, `IndexScan`, `Filter`, `HashJoin`, `SortMergeJoin`, `NestedLoopJoin`, `Sort`, `HashAggregate`, and `StreamAggregate` across varying cardinalities and selectivities.
- **Exit gate:** `calibrate` mode executes all 9 operator sweeps and emits structured `(operator, rows, selectivity, wall_time_ns)` measurements; unit tests pass.

### M11.2: Regression Fitting & `CostModel` Config Emission
- Regression fitting of per-tuple CPU, memory, and I/O weights from calibration measurements, emitted as a JSON `libopt` `CostModel` config.
- **Exit gate:** Regression fitter produces valid `CostModel` weights from calibration data; unit tests verify fit accuracy and JSON output.

### M11.3: `libopt` Calibrated Weight Loading & CLI Integration
- Mechanism to load calibrated `CostModel` weights into `libopt` / `QueryEngine` (via `--cost-config <file>` / `.load_cost_config <file>`).
- **Exit gate:** `QueryEngine` and `vec-sql` load calibrated weights into `libopt` and apply them during optimization; integration tests pass.

### M11.4: Cost-Ranking Correlation Report & Verification
- Correlation evaluator comparing default vs. calibrated `libopt` cost rankings against measured latency, with results recorded.
- **Exit gate:** Calibrated weights are generated and loaded; cost-ranking correlation versus measured latency improves over the defaults, with numbers recorded; all presets (`asan-ubsan`, `tsan`, `release`) pass.

## M12: Performance Tuning & Final Report
Split into four sub-milestones (M12.1–M12.4):

### M12.1: Hot-Path Kernel Optimization (Prefetching & Branchless Compaction)
- Profile and optimize hot execution paths: hash-probe software prefetching and branchless selection compaction.
- **Exit gate:** Hot-path optimizations pass correctness tests with measured microbenchmark improvements.

### M12.2: Late Materialization & Block-Size (`VECTOR_SIZE` / Row-Group) Tuning
- Implement late materialization and tune `VECTOR_SIZE` and row-group size for cache efficiency.
- **Exit gate:** Late materialization tests pass; tuned block-size parameters and before/after measurements are recorded.

### M12.3: TPC-H SF=1 Single-Core Targets & SF=10 Multi-Core Scaling
- Measure SF=1 single-core targets (Q6 < 25 ms, Q1 < 80 ms, Q3 and Q5 < 150 ms) and SF=10 multi-core scaling (1 vs. N cores).
- **Exit gate:** SF=1 targets are met (or each miss is documented with profiling evidence) and SF=10 scaling numbers are recorded.

### M12.4: Final Benchmark Report, `README.md` & Full Sanitizer Sign-Off
- Publish `docs/benchmark_report.md` covering scalar vs. SIMD, 1 vs. N cores, and uncalibrated vs. calibrated plans.
- Write `README.md` with build and run instructions, and run a final pass across ASan, UBSan, TSan, and Release.
- **Exit gate:** Report and README are complete; all presets (`asan-ubsan`, `tsan`, `release`) pass cleanly.

---

## Dependency Overview

```mermaid
flowchart LR
  M1 --> M2 --> M3 --> M5
  M2 --> M4 --> M5
  M5 --> M6 --> M7 --> M8 --> M9 --> M10 --> M11 --> M12
```

## PRD Phase Mapping

| PRD Phase | Milestones |
|---|---|
| Phase 1: Foundation, Storage & `libopt` Wiring | M1–M3 |
| Phase 2: SIMD Engine & Unary/Aggregate Operators | M4–M6 |
| Phase 3: Full 10-Operator Coverage & Joins | M7 |
| Phase 4: Parallelism & Extended TPC-H | M8–M9 |
| Phase 5: Calibration, Profiling & Optimization | M10–M12 |
