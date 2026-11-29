cmake_minimum_required(VERSION 3.24)
project(sql_executor VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/CompilerWarnings.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/Sanitizers.cmake")

include(FetchContent)

# GoogleTest
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.14.0
    GIT_SHALLOW TRUE
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)

# Google Benchmark
FetchContent_Declare(
    googlebenchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG v1.8.3
    GIT_SHALLOW TRUE
)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)

# sql-optimizer (libopt) pinned to verified commit
FetchContent_Declare(
    sql_optimizer
    GIT_REPOSITORY https://github.com/dylandizon/sql-optimizer.git
    GIT_TAG 0c5281c040cfa7f252190b8730531282e725ba00
)

FetchContent_MakeAvailable(googletest googlebenchmark sql_optimizer)

option(VEC_SQL_DECIMAL_AS_INT64 "Represent DECIMAL as scaled INT64 instead of FLOAT64" OFF)

# Core execution engine library
add_library(libvec
    src/catalog/catalog.cpp
    src/catalog/catalog_bridge.cpp
    src/vector/memory.cpp
    src/vector/column_vector.cpp
    src/vector/data_chunk.cpp
    src/storage/table.cpp
    src/storage/loader.cpp
    src/storage/stats.cpp
    src/storage/btree.cpp
    src/expr/simd_ops.cpp
    src/expr/expr_evaluator.cpp
    src/expr/like_ops.cpp
    src/exec/pipeline.cpp
    src/exec/thread_pool.cpp
    src/exec/operators.cpp
    src/exec/join_operators.cpp
    src/exec/plan_lowering.cpp
    src/exec/plan_serializer.cpp
    src/sql/lexer.cpp
    src/sql/parser.cpp
    src/sql/binder.cpp
    src/sql/engine.cpp
    src/sql/tpch_benchmark.cpp
    src/cli/cli_runner.cpp
    src/calib/calibrator.cpp
    src/calib/cost_fitter.cpp
    src/calib/calibrated_optimizer.cpp
    src/calib/correlation.cpp
)

if(VEC_SQL_DECIMAL_AS_INT64)
    target_compile_definitions(libvec PUBLIC VEC_SQL_DECIMAL_AS_INT64)
endif()

target_include_directories(libvec
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(libvec
    PUBLIC
        libopt
)

vec_set_project_warnings(libvec)
vec_enable_sanitizers(libvec)

# CLI executable
add_executable(vec-sql
    src/cli/main.cpp
)
target_link_libraries(vec-sql PRIVATE libvec)
vec_set_project_warnings(vec-sql)
vec_enable_sanitizers(vec-sql)

enable_testing()
add_subdirectory(tests)
add_subdirectory(bench)
