#include <benchmark/benchmark.h>

#include <cstdint>
#include <vector>

#include "vec/expr/simd_ops.hpp"
#include "vec/vector/types.hpp"

namespace {

using namespace vec::expr;
using namespace vec::vector;

static void BM_FilterCompareInt64(benchmark::State& state) {
    const auto backend = static_cast<SimdBackend>(state.range(0));
    SetForcedBackend(backend);

    alignas(64) std::vector<int64_t> data(kVectorSize);
    alignas(64) std::vector<uint16_t> sel(kVectorSize);
    for (size_t i = 0; i < kVectorSize; ++i) {
        data[i] = static_cast<int64_t>(i % 50);
    }

    for (auto _ : state) {
        size_t n = FilterCompareInt64Const(data.data(), 24, kVectorSize, opt::CompOp::kLt,
                                           sel.data());
        benchmark::DoNotOptimize(n);
        benchmark::DoNotOptimize(sel.data());
    }
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(kVectorSize));
    SetForcedBackend(std::nullopt);
}

static void BM_ProjectArithFloat64(benchmark::State& state) {
    const auto backend = static_cast<SimdBackend>(state.range(0));
    SetForcedBackend(backend);

    alignas(64) std::vector<double> price(kVectorSize, 1234.56);
    alignas(64) std::vector<double> discount(kVectorSize, 0.05);
    alignas(64) std::vector<double> out(kVectorSize);

    for (auto _ : state) {
        ArithFloat64(price.data(), discount.data(), out.data(), kVectorSize, opt::ArithOp::kMul);
        benchmark::DoNotOptimize(out.data());
    }
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(kVectorSize));
    SetForcedBackend(std::nullopt);
}

static void BM_HashInt64(benchmark::State& state) {
    const auto backend = static_cast<SimdBackend>(state.range(0));
    SetForcedBackend(backend);

    alignas(64) std::vector<int64_t> keys(kVectorSize);
    alignas(64) std::vector<uint64_t> hashes(kVectorSize);
    for (size_t i = 0; i < kVectorSize; ++i) {
        keys[i] = static_cast<int64_t>(i * 2654435761ULL);
    }

    for (auto _ : state) {
        HashInt64(keys.data(), hashes.data(), kVectorSize);
        benchmark::DoNotOptimize(hashes.data());
    }
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(kVectorSize));
    SetForcedBackend(std::nullopt);
}

BENCHMARK(BM_FilterCompareInt64)->Arg(0)->Arg(1)->Arg(2);
BENCHMARK(BM_ProjectArithFloat64)->Arg(0)->Arg(1)->Arg(2);
BENCHMARK(BM_HashInt64)->Arg(0)->Arg(1)->Arg(2);

}  // namespace
