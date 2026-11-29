# Product Requirements Document (PRD): Vectorized C++20 SQL Query Execution Engine

## 1. Overview & Objectives

### 1.1 Vision
Build a high-performance, in-process **Vectorized OLAP SQL Query Execution Engine** in C++20 powered by columnar storage, explicit SIMD kernels, and cache-conscious batch processing. The engine delegates cost-based query optimization to the existing `sql-optimizer` (`libopt`) Volcano/Cascades optimizer and targets analytical workloads benchmarked against **TPC-H** (Scale Factors 1 and 10).

### 1.2 Core Objectives
* **Seamless `libopt` Integration:** Consume `sql-optimizer` in-process via CMake `FetchContent`, translating SQL and catalog statistics into `opt::LogicalPlanNodePtr` and lowering all 10 `opt::PhysicalOp` variants into vectorized execution pipelines.
* **Vectorized & SIMD-Accelerated Execution:** Process columnar batches (`DataChunk`s of 1,024–2,048 rows) sized to fit in L1/L2 CPU cache, leveraging AVX2 / AVX-512 (with scalar fallback) for predicate filtering, arithmetic evaluation, hashing, and aggregation.
* **TPC-H Analytical Benchmark Coverage:** Execute core TPC-H analytical queries end-to-end with verified numerical exactness against a reference oracle (DuckDB or SQLite) and competitive single-core and multi-core throughput.
* **Closed-Loop Cost Calibration:** Benchmark physical operators and feed measured hardware costs back into `libopt`'s `CostModel` weights so optimizer cost rankings match real execution latency.

### 1.3 Non-Goals (v1)
* Full OLTP ACID transactions, MVCC, or write-ahead logging (WAL).
* Distributed multi-node execution or network wire protocols (e.g., PostgreSQL wire protocol).
* JIT LLVM/Cranelift code generation (v1 focuses strictly on pre-compiled vectorized SIMD primitives).
* Unbounded out-of-core disk spilling for every operator (optional spill-to-disk for `Sort` and `HashJoin` is deferred to post-v1 unless needed for SF=10).

---

## 2. System Architecture & `libopt` Integration

### 2.1 End-to-End Query Lifecycle
1. **SQL Frontend (Lexer & Parser):** Parses SQL text into an AST supporting TPC-H `SELECT` queries (`FROM`, `JOIN`, `WHERE`, `GROUP BY`, `HAVING`, `ORDER BY`, `LIMIT`, aliases, subqueries where applicable).
2. **Semantic Binder:** Resolves table/column names against the engine's `Catalog`, performs type checking and implicit casts, and constructs an `opt::LogicalPlanNodePtr` using `opt::PlanBuilder` along with root `opt::PropertySet` (`order_by`).
3. **Cost-Based Optimization (`libopt`):** Calls `opt::Optimizer::Optimize(logical_plan, required_props)` in-process, passing catalog metadata (`row_count`, `ndv`, `min`, `max`, B-Tree indexes) synced to `opt::Catalog`.
4. **Physical Plan Lowering:** Visits the returned `opt::PhysicalPlanNodePtr` (`best_plan`) using `std::visit` over `opt::PhysicalOp` to construct a push-based **Pipeline DAG** of vectorized physical operators.
5. **Vectorized Execution:** Schedules pipelines across worker threads (morsel-driven parallelism), streaming `DataChunk`s from source scans through intermediate operators to blocking sinks (`HashJoin` build, `HashAggregate`, `Sort`, and final result collector).

### 2.2 Repository & Build Integration
* **Primary Mechanism (In-Process C++20):** Integrate `sql-optimizer` via CMake `FetchContent` (pinned to a commit/tag) or git submodule and link directly against the `libopt` CMake target.
* **Optional Out-of-Process Tooling:** Support JSON plan dump/load (`PlanLoader` / `opt-cli` JSON serialization) for debugging, deterministic plan replay, and isolating execution benchmarks from optimizer latency.

### 2.3 Catalog & ID Mapping Contract
The execution engine owns persistent/in-memory storage metadata and maintains a bidirectional registry mapping internal handles to `libopt` identifiers:

| Engine Entity | `libopt` Mapping | Synced Metadata |
|---|---|---|
| Internal `TableHandle` | `opt::TableId` | `row_count` |
| Internal `ColumnHandle` | `opt::ColumnId` | Data type (`INT64`, `FLOAT64`, etc.), `ndv` (HyperLogLog / exact), `min`, `max` |
| Internal `BTreeIndexHandle` | `opt::IndexId` | `name`, `unique`, ordered key `ColumnId` list |

---

## 3. Functional Requirements

### 3.1 SQL Frontend (Parser & Binder)
* **Supported Logical Operators (Mapped 1:1 to `libopt`):**
  * `LogicalScan` (`table_id`)
  * `LogicalFilter` (`predicate`)
  * `LogicalProject` (`projections`)
  * `LogicalJoin` (`INNER`, `LEFT`, `condition`)
  * `LogicalAggregate` (`group_by_cols`, `agg_exprs`: `COUNT`, `SUM`, `MIN`, `MAX`, `AVG`)
* **Supported Scalar Expressions (`opt::ScalarExpr`):**
  * Comparisons: `=`, `!=`, `<`, `<=`, `>`, `>=`
  * Logical & Nullability: `AND`, `OR`, `IS_NULL`, `IS_NOT_NULL`
  * Arithmetic: `+`, `-`, `*`, `/`
  * Leaves: Column references and literals (`bool`, `int64`, `float64`, `string`)
* **TPC-H Frontend Desugaring:**
  * `BETWEEN a AND b` lowers to `(x >= a) AND (x <= b)`.
  * `IN (v1, v2, ...)` lowers to chained `OR` equality predicates.
  * `DATE 'YYYY-MM-DD'` and `INTERVAL 'N' DAY/MONTH/YEAR` fold at bind time into `INT64` epoch days so `libopt` sees standard `INT64` range predicates and statistics.
  * `DECIMAL(p, s)` maps to scaled `INT64` (fixed-point) or `FLOAT64` (configurable per build/query mode; scaled `INT64` preferred for exact TPC-H revenue totals if `libopt` supports `INT64` arithmetic, or `FLOAT64` for initial `libopt` type parity).
  * `LIMIT` / `TOP` and `HAVING` (post-aggregation `LogicalFilter`) are bound as top-level wrappers or post-optimization operators if not natively represented in `libopt`.

### 3.2 Columnar Storage, B-Tree Index & Statistics Layer
* **Columnar Table Layout:**
  * Tables are partitioned horizontally into **Row Groups** (e.g., 65,536 or 131,072 rows each) for lock-free morsel-driven scanning.
  * Each Row Group stores columns contiguously in 64-byte aligned buffers (for aligned SIMD loads) alongside a validity bitmask (1 bit per row) and **Zone Maps** (per-row-group `min`, `max`, `null_count`) to enable row-group skipping during `SeqScan`.
  * String columns use a **Flat Offset + Data Buffer** (Arrow-style) or **German-style String Views** (16-byte struct: 4-byte length, 4-byte inline prefix, 8-byte pointer/inline suffix) for fast SIMD/prefix comparisons.
* **Data Ingestion:**
  * Native loader for TPC-H `dbgen` pipe-delimited `.tbl` files and standard CSV files with parallel parsing.
  * Optional binary columnar snapshot format (`.col` or Parquet read support) to avoid re-parsing `.tbl` files across benchmark runs.
* **B-Tree Index (`IndexScan` Support):**
  * In-memory cache-conscious B+-Tree (e.g., 256B–4KB nodes) keyed on `INT64` / composite keys, returning sorted `RowId`s.
  * Supports point lookups, range scans, and `pushed_predicate` evaluation to fulfill `opt::IndexScan`.
* **Statistics Collector (`ANALYZE`):**
  * Computes exact `row_count`, `min`, `max`, and `ndv` (exact hash set for small tables, HyperLogLog++ for large columns) on load and populates `opt::Catalog`.

### 3.3 Vectorized Data Model
* **`VECTOR_SIZE`:** Compile-time constant of **1,024** or **2,048** rows (tuned so working sets of 3–4 active columns stay resident in L1/L2 cache).
* **`ColumnVector`:** Contiguous 64-byte-aligned typed buffer (`int64_t*`, `double*`, `uint8_t*`, or `StringView*`) plus a `ValidityMask` (`uint64_t` bitset) and encoding tag (`FLAT`, `CONSTANT`, `DICTIONARY`).
* **`SelectionVector`:** Compact array of `uint16_t` active row indices (`sel_count <= VECTOR_SIZE`). Enables zero-copy filtering across consecutive operators without physically compacting column buffers until density drops below a threshold (e.g., 25%).
* **`DataChunk`:** Collection of `ColumnVector`s sharing a `count` and optional `SelectionVector`.

### 3.4 SIMD Expression Evaluation Engine
* **Vectorized `ScalarExpr` Evaluator:** Compiles `opt::ScalarExpr` trees into a flat, cache-friendly expression evaluation tree operating on entire `ColumnVector`s per call.
* **SIMD Architecture:**
  * Target **AVX2** (256-bit: 4x `int64` / `double` per instruction) and **AVX-512** (512-bit: 8x `int64` / `double`) via either Google Highway (`hwy`) or explicit `<immintrin.h>` intrinsics with runtime CPUID dispatch and a clean scalar fallback.
  * **SIMD Kernels Required:**
    * **Comparisons & Filtering:** Vectorized `cmpgt`/`cmpeq`/`cmplt` producing bitmasks converted to `SelectionVector` indices using `_tzcnt_u32` / lookup tables (branchless compaction).
    * **Arithmetic:** Fused vectorized `+`, `-`, `*`, `/` with null-mask bitwise `AND` propagation.
    * **Hashing:** Vectorized multiplicative/Murmur3/xxHash-style 64-bit hashing for `HashJoin` and `HashAggregate` keys.
    * **Aggregations:** SIMD horizontal/vertical reductions (`SUM`, `MIN`, `MAX`, `COUNT`) using accumulator registers.

### 3.5 Physical Operator Implementations (All 10 `libopt` Operators)
All 10 `opt::PhysicalOp` variants emitted by `libopt` must be lowered via `std::visit` and implemented in vectorized form:

| Category | `libopt` Operator | Vectorized Execution Strategy |
|---|---|---|
| **Scans** | `SeqScan` (`table_id`) | Morsel-driven row-group scanner emitting `DataChunk`s. Applies projection pushdown (reads only referenced columns) and Zone Map pruning when fused with an immediate `Filter`. |
| **Scans** | `IndexScan` (`table_id`, `index_id`, `pushed_predicate`) | Probes the B+-Tree index to retrieve matching `RowId`s in batches of `VECTOR_SIZE`, then gathers payload columns via late materialization. |
| **Unary** | `Filter` (`predicate`) | Evaluates `ScalarExpr` using SIMD comparisons to produce/intersect a `SelectionVector` (zero-copy). |
| **Unary** | `Project` (`projections`) | Evaluates arithmetic/column expressions into output `ColumnVector`s; zero-copy reference pass-through for unmodified columns. |
| **Unary** | `Sort` (`sort_keys`) | Blocking sink. Radices/sorts normalized fixed-width binary sort keys (prefix-encoded) using parallel radix sort or `pdqsort` + k-way merge, emitting sorted `DataChunk`s. |
| **Joins** | `HashJoin` (`INNER` / `LEFT`, `condition`) | Pipeline breaker on build side: builds a linear-probing or Robin Hood / partitioned flat hash table with vectorized 64-bit hashing and `std::pmr` arena storage for payload rows. Probe side performs vectorized batch probing and outputs matching `SelectionVector` pairs; `LEFT` join tracks matched bitmasks to emit NULL-padded non-matches. |
| **Joins** | `SortMergeJoin` (`INNER` / `LEFT`, `condition`, `left_keys`, `right_keys`) | Assumes inputs satisfy `libopt`'s `SortOrder` property. Advances vectorized cursors across sorted `DataChunk`s, handling duplicate key runs via a small buffered match window. |
| **Joins** | `NestedLoopJoin` (`INNER` / `LEFT`, `condition`) | Buffers right-side chunks in a `ChunkCollection`; iterates outer rows against vectorized inner chunks evaluating arbitrary non-equi `ScalarExpr` predicates. |
| **Aggregates** | `HashAggregate` (`group_by_cols`, `agg_exprs`) | Blocking sink. Thread-local partitioned hash tables (open addressing, SIMD key probing) accumulating `COUNT`, `SUM`, `MIN`, `MAX`, and `AVG` (`sum` + `count` state), followed by parallel finalization/merge. |
| **Aggregates** | `StreamAggregate` (`group_by_cols`, `agg_exprs`) | Streaming non-blocking operator assuming sorted input on `group_by_cols`. Detects group boundaries via SIMD adjacent-element comparison (`vec[i] != vec[i-1]`) and flushes completed groups immediately. |

### 3.6 Pipeline Execution & Memory Management
* **Push-Based Morsel-Driven Parallelism:**
  * Decompose the physical plan into linear **Pipelines** separated by pipeline breakers (`HashJoin` build, `HashAggregate`, `Sort`).
  * A thread pool pulls fixed-size **Morsels** (e.g., 1 Row Group = 65,536 rows) from the source operator and pushes `DataChunk`s through the pipeline without cross-thread synchronization until the sink.
* **Arena & Slab Allocation (`std::pmr`):**
  * Match `libopt`'s memory discipline by backing `DataChunk` scratch buffers, hash table payloads, and string arenas with per-thread `std::pmr::monotonic_buffer_resource` / `unsynchronized_pool_resource` to eliminate `malloc` contention on hot paths.

### 3.7 Cost Calibration Harness
* Provide a dedicated `calibrate` CLI mode that runs isolated microbenchmarks for `SeqScan`, `IndexScan`, `Filter`, `HashJoin`, `SortMergeJoin`, `NestedLoopJoin`, `Sort`, `HashAggregate`, and `StreamAggregate` across varying cardinalities and selectivities.
* Outputs empirically fitted CPU/memory/IO weight constants (per-tuple scan cost, hash build/probe cost, sort comparison cost) to update `libopt`'s `CostModel` configuration.

---

## 4. TPC-H Benchmark & Correctness Scope

### 4.1 Target TPC-H Query Set
To validate every physical operator, join topology, and SIMD kernel without stalling on exotic SQL syntax, v1 targets a curated core of TPC-H queries first, then expands:

| Tier | TPC-H Queries | Primary Engine Capabilities Exercised |
|---|---|---|
| **Tier 1 (Core Vectorized & SIMD)** | **Q6, Q1** | `SeqScan`, Zone Maps, SIMD range `Filter`, SIMD arithmetic `Project`, `HashAggregate`, `Sort`. |
| **Tier 2 (Multi-Way Joins)** | **Q3, Q5, Q10, Q14** | 3-to-6-way `HashJoin` / `SortMergeJoin` chosen by `libopt` bushy/left-deep search, `StreamAggregate`, `OrderBy` enforcers. |
| **Tier 3 (Extended OLAP)** | **Q9, Q12, Q18, Q19** | Complex `OR`/`AND` predicates, `LEFT` joins, `HAVING`, `IN`/`LIKE` expressions, high-cardinality `HashAggregate`. |

### 4.2 Correctness & Differential Testing
* **Oracle Verification:** Run every TPC-H query at SF=0.01 and SF=0.1 against DuckDB (or SQLite) and assert exact row-set equality (with floating-point tolerance of `1e-6` if using `FLOAT64`, or exact equality if using scaled `INT64`).
* **Operator Forced-Plan Tests:** Verify all 10 `libopt` physical operators produce identical results by forcing alternative plans (e.g., `HashJoin` vs. `SortMergeJoin` vs. `NestedLoopJoin`; `HashAggregate` vs. `StreamAggregate`; `SeqScan` vs. `IndexScan`).

### 4.3 Performance Targets (SF=1, ~6M `lineitem` rows)
* **TPC-H Q6 (Single-Core):** Less than **25 ms** (memory-bandwidth bound with SIMD filter + sum).
* **TPC-H Q1 (Single-Core):** Less than **80 ms** (4-group `HashAggregate` over 6M rows).
* **TPC-H Q3 / Q5 (Single-Core):** Less than **150 ms** (multi-way `HashJoin` + aggregation).
* **Multi-Core Scaling:** Greater than **4x speedup** on an 8-core CPU at SF=10 via morsel-driven parallelism.
* **SIMD Speedup:** Demonstrable **2.5x–4x** speedup on `Filter` and arithmetic `Project` microbenchmarks compared to the scalar fallback build.

---

## 5. Non-Functional Requirements & Engineering Standards

* **Language & Build:** C++20/23, CMake 3.24+, Ninja, Clang/GCC with `-O3 -march=native` for release benchmarks.
* **Memory Safety & Correctness:** All unit and integration tests must pass cleanly under **ASan** and **UBSan**; multi-threaded pipeline tests must pass under **TSan**.
* **Determinism:** Execution results must be deterministic across thread counts (when `ORDER BY` is present) and across repeated runs.
* **Observability & Profiling:**
  * `EXPLAIN` (logical plan + `libopt` physical plan with estimated rows and cost).
  * `EXPLAIN ANALYZE` (per-operator actual rows emitted, wall-clock time, SIMD vs. scalar path, and cache/morsel stats).
  * Google Benchmark suite for microbenchmarks (`Filter`, `HashJoin`, `HashAggregate`) and full TPC-H queries, plus `perf stat` scripts tracking IPC, L1/LLC cache misses, and branch mispredictions.
* **CLI Interface:** Interactive/batch CLI (`vec-sql`) supporting `.load <dir>`, `.analyze`, `.explain <sql>`, `.explain_analyze <sql>`, and `.benchmark tpch`.

---

## 6. Phased Implementation Roadmap

### Phase 1: Foundation, Storage & `libopt` Wiring
* Set up CMake project with `FetchContent` pulling `sql-optimizer` (`libopt`), GoogleTest, and Google Benchmark.
* Implement `ColumnVector`, `SelectionVector`, `DataChunk`, `ValidityMask`, and `std::pmr` memory arenas.
* Build columnar `Table` storage, parallel TPC-H `.tbl` loader, Zone Maps, and `Catalog` sync + ID mapping to `opt::Catalog`.
* Implement `SeqScan`, `Filter`, `Project`, and `EXPLAIN` output.

### Phase 2: SIMD Expression Engine & Unary/Aggregate Operators
* Implement vectorized `ScalarExpr` evaluator with AVX2/AVX-512 kernels and scalar fallback.
* Implement `HashAggregate`, `StreamAggregate`, and `Sort`.
* Build SQL lexer, parser, and binder for single-table queries.
* **Milestone Gate:** TPC-H **Q6** and **Q1** pass differential oracle tests at SF=0.1 and SF=1 with ASan/UBSan clean.

### Phase 3: Full 10-Operator Coverage & Joins
* Implement vectorized `HashJoin` (`INNER`, `LEFT`), `SortMergeJoin` (`INNER`, `LEFT`), and `NestedLoopJoin` (`INNER`, `LEFT`).
* Implement in-memory B+-Tree index and `IndexScan` (with `pushed_predicate`).
* Complete `std::visit` lowering for all 10 `opt::PhysicalOp` nodes and `PropertySet` (`SortOrder`) enforcement.
* **Milestone Gate:** TPC-H **Q3, Q5, Q10, Q14** pass oracle verification; forced-plan equivalence tests pass across all 10 operators.

### Phase 4: Morsel-Driven Parallelism & Extended TPC-H
* Implement push-based `Pipeline` executor with thread pool and morsel scheduling.
* Add thread-local partitioned `HashAggregate` and parallel `HashJoin` build/probe.
* Add remaining SQL desugaring (`HAVING`, `LIMIT`, `IN`, `BETWEEN`, `CASE`/`LIKE` if extending `ScalarExpr`) for Tier 3 TPC-H queries (**Q9, Q12, Q18, Q19**).
* **Milestone Gate:** TSan clean under multi-threaded TPC-H SF=1 and SF=10 runs.

### Phase 5: Cost Calibration, Profiling & Optimization
* Build the operator microbenchmark & `libopt` `CostModel` calibration harness.
* Profile with `perf` (IPC, LLC misses, branch misses) and optimize hot paths (e.g., prefetching in `HashJoin` probe, branchless `SelectionVector` compaction, late materialization).
* Publish benchmark report comparing Scalar vs. SIMD, Single-Core vs. Multi-Core, and Uncalibrated vs. Calibrated `libopt` plans on TPC-H SF=1 and SF=10.

---

## 7. Risks, Contract Gaps & Mitigations

| Risk / Gap | Impact on TPC-H | Mitigation |
|---|---|---|
| **`libopt` lacks `DATE` / `DECIMAL` types** | TPC-H relies heavily on date ranges and decimal currency math. | Fold `DATE`/`INTERVAL` literals to `INT64` epoch days in the binder; represent decimals as `FLOAT64` initially (or fixed-scale `INT64` with post-projection scaling) so `libopt` stats (`min`, `max`, `ndv`) work without modifying `libopt`. |
| **`libopt` lacks `LIMIT`, `CASE`, or `LIKE` in `ScalarExpr`** | Blocks queries like Q3 (`LIMIT 10`), Q12/Q14 (`CASE`), and Q9 (`LIKE`). | Apply `LIMIT` as a top-level execution wrapper above `best_plan`. For `CASE` and `LIKE`, either extend `libopt`'s `ScalarExpr` with minimal additive nodes or evaluate them in a post-optimizer projection/filter pass where cardinality impact is localized. |
| **Join Skew & Hash Table Resizing** | Slows `HashJoin` and `HashAggregate` on SF=10. | Use `libopt`'s `estimated_rows` to pre-size hash tables (avoiding rehashes) and adopt power-of-two capacity with Fibonacci hashing to minimize clustering. |
| **SIMD Portability (x86 vs. ARM)** | Hardcoded AVX2 intrinsics fail on Apple Silicon / ARM runners. | Abstract SIMD kernels behind a thin internal header (`simd_ops.hpp`) or Google Highway, maintaining a bit-identical scalar fallback verified in CI. |
