add_executable(vec_tests
    test_libopt_smoke.cpp
    test_vector_model.cpp
    test_storage_catalog.cpp
    test_simd_expr.cpp
    test_pipeline_exec.cpp
    test_sql_frontend.cpp
    test_joins_tpch.cpp
    test_parallel_exec.cpp
    test_tpch_tier3.cpp
    test_telemetry.cpp
    test_plan_serializer.cpp
    test_cli_benchmark.cpp
    test_calibration.cpp
    test_cost_fitter.cpp
    test_cost_loading.cpp
    test_cost_correlation.cpp
    test_late_materialization.cpp
)

target_link_libraries(vec_tests
    PRIVATE
        libvec
        GTest::gtest_main
)

vec_set_project_warnings(vec_tests)
vec_enable_sanitizers(vec_tests)

include(GoogleTest)
gtest_discover_tests(vec_tests DISCOVERY_TIMEOUT 30)
