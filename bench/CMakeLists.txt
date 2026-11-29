add_executable(vec_benchmarks
    bench_smoke.cpp
    bench_simd.cpp
    bench_parallel.cpp
    bench_operators.cpp
)

target_link_libraries(vec_benchmarks
    PRIVATE
        libvec
        benchmark::benchmark_main
)

vec_set_project_warnings(vec_benchmarks)
vec_enable_sanitizers(vec_benchmarks)
