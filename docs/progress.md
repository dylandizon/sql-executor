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
