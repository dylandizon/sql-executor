#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "opt/ir/scalar_expr.hpp"

namespace vec::expr {

enum class SimdBackend : uint8_t {
    kScalar = 0,
    kAvx2 = 1,
    kAvx512 = 2,
};

/// Detects the best SIMD backend supported by the host CPU at runtime via CPUID.
SimdBackend DetectCpuBackend() noexcept;

/// Returns the currently active backend (forced backend if set, otherwise DetectCpuBackend()).
SimdBackend ActiveBackend() noexcept;

/// Overrides the active backend (pass std::nullopt to restore automatic CPUID dispatch).
void SetForcedBackend(std::optional<SimdBackend> backend) noexcept;

const char* BackendName(SimdBackend backend) noexcept;

// ============================================================================
// Comparisons producing SelectionVector (branchless SIMD compaction)
// ============================================================================

/// Compares `lhs[i] <op> rhs[i]` for `i in [0, count)` (or `in_sel[0..count-1]` if non-null),
/// writing matching row indices into `out_sel` and returning the match count.
size_t FilterCompareInt64(const int64_t* lhs, const int64_t* rhs, size_t count, opt::CompOp op,
                          uint16_t* out_sel, const uint16_t* in_sel = nullptr) noexcept;

/// Compares `lhs[i] <op> rhs_const` for `i in [0, count)` (or `in_sel[0..count-1]`).
size_t FilterCompareInt64Const(const int64_t* lhs, int64_t rhs_const, size_t count, opt::CompOp op,
                               uint16_t* out_sel, const uint16_t* in_sel = nullptr) noexcept;

/// Compares `lhs[i] <op> rhs[i]` for `double`.
size_t FilterCompareFloat64(const double* lhs, const double* rhs, size_t count, opt::CompOp op,
                            uint16_t* out_sel, const uint16_t* in_sel = nullptr) noexcept;

/// Compares `lhs[i] <op> rhs_const` for `double`.
size_t FilterCompareFloat64Const(const double* lhs, double rhs_const, size_t count, opt::CompOp op,
                                 uint16_t* out_sel, const uint16_t* in_sel = nullptr) noexcept;

// ============================================================================
// Arithmetic (+, -, *, /)
// ============================================================================

void ArithInt64(const int64_t* lhs, const int64_t* rhs, int64_t* out, size_t count,
                opt::ArithOp op) noexcept;

void ArithInt64Const(const int64_t* lhs, int64_t rhs_const, int64_t* out, size_t count,
                     opt::ArithOp op) noexcept;

void ArithFloat64(const double* lhs, const double* rhs, double* out, size_t count,
                  opt::ArithOp op) noexcept;

void ArithFloat64Const(const double* lhs, double rhs_const, double* out, size_t count,
                       opt::ArithOp op) noexcept;

// ============================================================================
// 64-bit Vectorized Hashing (bit-identical across Scalar / AVX2 / AVX-512)
// ============================================================================

void HashInt64(const int64_t* keys, uint64_t* out_hashes, size_t count) noexcept;
void HashFloat64(const double* keys, uint64_t* out_hashes, size_t count) noexcept;
void CombineHashes(const uint64_t* lhs, const uint64_t* rhs, uint64_t* out, size_t count) noexcept;

// ============================================================================
// Vectorized Reductions (SUM, MIN, MAX, COUNT)
// ============================================================================

int64_t ReduceSumInt64(const int64_t* data, const uint64_t* validity_words, size_t count,
                       size_t& out_valid_count) noexcept;

double ReduceSumFloat64(const double* data, const uint64_t* validity_words, size_t count,
                        size_t& out_valid_count) noexcept;

int64_t ReduceMinInt64(const int64_t* data, const uint64_t* validity_words, size_t count,
                       size_t& out_valid_count) noexcept;

int64_t ReduceMaxInt64(const int64_t* data, const uint64_t* validity_words, size_t count,
                       size_t& out_valid_count) noexcept;

double ReduceMinFloat64(const double* data, const uint64_t* validity_words, size_t count,
                        size_t& out_valid_count) noexcept;

double ReduceMaxFloat64(const double* data, const uint64_t* validity_words, size_t count,
                        size_t& out_valid_count) noexcept;

}  // namespace vec::expr
