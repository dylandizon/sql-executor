# Progress Log

## Milestone 1: Project Skeleton & `libopt` Wiring
**Status:** Complete (pending final verification)

### Completed
- Created CMake 3.24+ / Ninja build system with `FetchContent` for `sql-optimizer` (`libopt`, pinned to `0c5281c040cfa7f252190b8730531282e725ba00`), GoogleTest (`v1.14.0`), and Google Benchmark (`v1.8.3`).
- Added `CMakePresets.json` with `debug`, `asan-ubsan`, `tsan`, and `release` (`-O3 -march=native`) presets.
- Created modular directory layout: `include/vec/{catalog}`, `src/{storage,vector,expr,exec,sql,catalog,cli}`, `tests/`, and `bench/`.
- Implemented `vec::catalog::FormatPhysicalPlan` using `std::visit` over all 10 `opt::PhysicalOp` variants.
- Added `tests/test_libopt_smoke.cpp` (building `Scan->Filter->Project` and `Join->Aggregate` logical plans and optimizing via `opt::Optimizer::Optimize`) and `bench/bench_smoke.cpp`.
- Added `scripts/check.sh` and `scripts/check.ps1` to configure, build, and test `asan-ubsan`, `tsan`, and `release`.

### Open Issues / Notes
- Native Windows MSVC/Clang toolchains are not on PATH; builds and sanitizers run cleanly in WSL Ubuntu (CMake 3.28.3, Ninja 1.11.1, GCC 13.3.0 / Clang 18.1.3).
