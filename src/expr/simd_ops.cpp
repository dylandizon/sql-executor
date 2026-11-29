#include "vec/expr/simd_ops.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <limits>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define VEC_X86_64 1
#else
#define VEC_X86_64 0
#endif

namespace vec::expr {

namespace {

std::atomic<int> g_forced_backend{-1};

// Precomputed 4-bit mask -> 4x uint16_t index offsets for branchless AVX2 compaction.
struct Mask4Table {
    alignas(16) uint16_t indices[16][4]{};
    uint8_t counts[16]{};

    constexpr Mask4Table() noexcept {
        for (int mask = 0; mask < 16; ++mask) {
            uint8_t c = 0;
            for (int b = 0; b < 4; ++b) {
                if ((mask >> b) & 1) {
                    indices[mask][c++] = static_cast<uint16_t>(b);
                }
            }
            counts[mask] = c;
        }
    }
};

constexpr Mask4Table kMask4Table{};

inline bool EvalCompInt64(int64_t a, int64_t b, opt::CompOp op) noexcept {
    switch (op) {
        case opt::CompOp::kEq:
            return a == b;
        case opt::CompOp::kNe:
            return a != b;
        case opt::CompOp::kLt:
            return a < b;
        case opt::CompOp::kLe:
            return a <= b;
        case opt::CompOp::kGt:
            return a > b;
        case opt::CompOp::kGe:
            return a >= b;
    }
    return false;
}

inline bool EvalCompFloat64(double a, double b, opt::CompOp op) noexcept {
    switch (op) {
        case opt::CompOp::kEq:
            return a == b;
        case opt::CompOp::kNe:
            return a != b;
        case opt::CompOp::kLt:
            return a < b;
        case opt::CompOp::kLe:
            return a <= b;
        case opt::CompOp::kGt:
            return a > b;
        case opt::CompOp::kGe:
            return a >= b;
    }
    return false;
}

inline bool IsRowValid(const uint64_t* validity_words, size_t i) noexcept {
    return validity_words == nullptr || ((validity_words[i / 64] >> (i % 64)) & 1ULL) != 0;
}

// Murmur3 64-bit finalizer
inline uint64_t MurmurMix64(uint64_t k) noexcept {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

// ============================================================================
// Scalar Implementations
// ============================================================================

size_t FilterCompareInt64_Scalar(const int64_t* lhs, const int64_t* rhs, size_t count,
                                   opt::CompOp op, uint16_t* out_sel,
                                   const uint16_t* in_sel) noexcept {
    size_t out_cnt = 0;
    if (in_sel == nullptr) {
        for (size_t i = 0; i < count; ++i) {
            const bool match = EvalCompInt64(lhs[i], rhs[i], op);
            out_sel[out_cnt] = static_cast<uint16_t>(i);
            out_cnt += static_cast<size_t>(match);
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            const uint16_t idx = in_sel[i];
            const bool match = EvalCompInt64(lhs[idx], rhs[idx], op);
            out_sel[out_cnt] = idx;
            out_cnt += static_cast<size_t>(match);
        }
    }
    return out_cnt;
}

size_t FilterCompareInt64Const_Scalar(const int64_t* lhs, int64_t rhs_const, size_t count,
                                        opt::CompOp op, uint16_t* out_sel,
                                        const uint16_t* in_sel) noexcept {
    size_t out_cnt = 0;
    if (in_sel == nullptr) {
        for (size_t i = 0; i < count; ++i) {
            const bool match = EvalCompInt64(lhs[i], rhs_const, op);
            out_sel[out_cnt] = static_cast<uint16_t>(i);
            out_cnt += static_cast<size_t>(match);
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            const uint16_t idx = in_sel[i];
            const bool match = EvalCompInt64(lhs[idx], rhs_const, op);
            out_sel[out_cnt] = idx;
            out_cnt += static_cast<size_t>(match);
        }
    }
    return out_cnt;
}

size_t FilterCompareFloat64_Scalar(const double* lhs, const double* rhs, size_t count,
                                     opt::CompOp op, uint16_t* out_sel,
                                     const uint16_t* in_sel) noexcept {
    size_t out_cnt = 0;
    if (in_sel == nullptr) {
        for (size_t i = 0; i < count; ++i) {
            const bool match = EvalCompFloat64(lhs[i], rhs[i], op);
            out_sel[out_cnt] = static_cast<uint16_t>(i);
            out_cnt += static_cast<size_t>(match);
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            const uint16_t idx = in_sel[i];
            const bool match = EvalCompFloat64(lhs[idx], rhs[idx], op);
            out_sel[out_cnt] = idx;
            out_cnt += static_cast<size_t>(match);
        }
    }
    return out_cnt;
}

size_t FilterCompareFloat64Const_Scalar(const double* lhs, double rhs_const, size_t count,
                                          opt::CompOp op, uint16_t* out_sel,
                                          const uint16_t* in_sel) noexcept {
    size_t out_cnt = 0;
    if (in_sel == nullptr) {
        for (size_t i = 0; i < count; ++i) {
            const bool match = EvalCompFloat64(lhs[i], rhs_const, op);
            out_sel[out_cnt] = static_cast<uint16_t>(i);
            out_cnt += static_cast<size_t>(match);
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            const uint16_t idx = in_sel[i];
            const bool match = EvalCompFloat64(lhs[idx], rhs_const, op);
            out_sel[out_cnt] = idx;
            out_cnt += static_cast<size_t>(match);
        }
    }
    return out_cnt;
}

void ArithInt64_Scalar(const int64_t* lhs, const int64_t* rhs, int64_t* out, size_t count,
                       opt::ArithOp op) noexcept {
    switch (op) {
        case opt::ArithOp::kAdd:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] + rhs[i];
            break;
        case opt::ArithOp::kSub:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] - rhs[i];
            break;
        case opt::ArithOp::kMul:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] * rhs[i];
            break;
        case opt::ArithOp::kDiv:
            for (size_t i = 0; i < count; ++i) out[i] = (rhs[i] != 0) ? (lhs[i] / rhs[i]) : 0;
            break;
    }
}

void ArithInt64Const_Scalar(const int64_t* lhs, int64_t rhs_const, int64_t* out, size_t count,
                            opt::ArithOp op) noexcept {
    switch (op) {
        case opt::ArithOp::kAdd:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] + rhs_const;
            break;
        case opt::ArithOp::kSub:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] - rhs_const;
            break;
        case opt::ArithOp::kMul:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] * rhs_const;
            break;
        case opt::ArithOp::kDiv:
            if (rhs_const == 0) {
                std::memset(out, 0, count * sizeof(int64_t));
            } else {
                for (size_t i = 0; i < count; ++i) out[i] = lhs[i] / rhs_const;
            }
            break;
    }
}

void ArithFloat64_Scalar(const double* lhs, const double* rhs, double* out, size_t count,
                         opt::ArithOp op) noexcept {
    switch (op) {
        case opt::ArithOp::kAdd:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] + rhs[i];
            break;
        case opt::ArithOp::kSub:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] - rhs[i];
            break;
        case opt::ArithOp::kMul:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] * rhs[i];
            break;
        case opt::ArithOp::kDiv:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] / rhs[i];
            break;
    }
}

void ArithFloat64Const_Scalar(const double* lhs, double rhs_const, double* out, size_t count,
                              opt::ArithOp op) noexcept {
    switch (op) {
        case opt::ArithOp::kAdd:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] + rhs_const;
            break;
        case opt::ArithOp::kSub:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] - rhs_const;
            break;
        case opt::ArithOp::kMul:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] * rhs_const;
            break;
        case opt::ArithOp::kDiv:
            for (size_t i = 0; i < count; ++i) out[i] = lhs[i] / rhs_const;
            break;
    }
}

void HashInt64_Scalar(const int64_t* keys, uint64_t* out_hashes, size_t count) noexcept {
    for (size_t i = 0; i < count; ++i) {
        out_hashes[i] = MurmurMix64(static_cast<uint64_t>(keys[i]));
    }
}

void CombineHashes_Scalar(const uint64_t* lhs, const uint64_t* rhs, uint64_t* out,
                          size_t count) noexcept {
    for (size_t i = 0; i < count; ++i) {
        uint64_t h = lhs[i];
        h ^= rhs[i] + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        out[i] = h;
    }
}

// ============================================================================
// AVX2 Implementations
// ============================================================================
#if VEC_X86_64

__attribute__((target("avx2"))) inline __m256i Avx2MulEpi64(__m256i a, __m256i b) noexcept {
    // Exact 64-bit wraparound multiplication using 32-bit multipliers:
    // (a_hi * 2^32 + a_lo) * (b_hi * 2^32 + b_lo) mod 2^64
    __m256i b_hi = _mm256_srli_epi64(b, 32);
    __m256i a_hi = _mm256_srli_epi64(a, 32);
    __m256i lo_lo = _mm256_mul_epu32(a, b);
    __m256i a_lo_b_hi = _mm256_mul_epu32(a, b_hi);
    __m256i a_hi_b_lo = _mm256_mul_epu32(a_hi, b);
    __m256i cross = _mm256_slli_epi64(_mm256_add_epi64(a_lo_b_hi, a_hi_b_lo), 32);
    return _mm256_add_epi64(lo_lo, cross);
}

__attribute__((target("avx2"))) inline __m256i Avx2CmpInt64(__m256i a, __m256i b,
                                                            opt::CompOp op) noexcept {
    switch (op) {
        case opt::CompOp::kEq:
            return _mm256_cmpeq_epi64(a, b);
        case opt::CompOp::kNe:
            return _mm256_xor_si256(_mm256_cmpeq_epi64(a, b), _mm256_set1_epi64x(-1));
        case opt::CompOp::kGt:
            return _mm256_cmpgt_epi64(a, b);
        case opt::CompOp::kLt:
            return _mm256_cmpgt_epi64(b, a);
        case opt::CompOp::kGe:
            return _mm256_xor_si256(_mm256_cmpgt_epi64(b, a), _mm256_set1_epi64x(-1));
        case opt::CompOp::kLe:
            return _mm256_xor_si256(_mm256_cmpgt_epi64(a, b), _mm256_set1_epi64x(-1));
    }
    return _mm256_setzero_si256();
}

__attribute__((target("avx2"))) inline __m256d Avx2CmpFloat64(__m256d a, __m256d b,
                                                              opt::CompOp op) noexcept {
    switch (op) {
        case opt::CompOp::kEq:
            return _mm256_cmp_pd(a, b, _CMP_EQ_OQ);
        case opt::CompOp::kNe:
            return _mm256_cmp_pd(a, b, _CMP_NEQ_UQ);
        case opt::CompOp::kLt:
            return _mm256_cmp_pd(a, b, _CMP_LT_OQ);
        case opt::CompOp::kLe:
            return _mm256_cmp_pd(a, b, _CMP_LE_OQ);
        case opt::CompOp::kGt:
            return _mm256_cmp_pd(a, b, _CMP_GT_OQ);
        case opt::CompOp::kGe:
            return _mm256_cmp_pd(a, b, _CMP_GE_OQ);
    }
    return _mm256_setzero_pd();
}

__attribute__((target("avx2"))) inline size_t Avx2Compact4(int mask, size_t base_idx,
                                                           uint16_t* out_sel) noexcept {
    const __m128i offsets =
        _mm_loadl_epi64(reinterpret_cast<const __m128i*>(kMask4Table.indices[mask]));
    const __m128i base_v = _mm_set1_epi16(static_cast<int16_t>(base_idx));
    const __m128i result = _mm_add_epi16(offsets, base_v);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(out_sel), result);
    return kMask4Table.counts[mask];
}

__attribute__((target("avx2"))) size_t FilterCompareInt64_Avx2(const int64_t* lhs,
                                                               const int64_t* rhs, size_t count,
                                                               opt::CompOp op, uint16_t* out_sel,
                                                               const uint16_t* in_sel) noexcept {
    if (in_sel != nullptr) {
        return FilterCompareInt64_Scalar(lhs, rhs, count, op, out_sel, in_sel);
    }
    size_t out_cnt = 0;
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lhs + i));
        __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rhs + i));
        __m256i cmp = Avx2CmpInt64(va, vb, op);
        int mask = _mm256_movemask_pd(_mm256_castsi256_pd(cmp));
        out_cnt += Avx2Compact4(mask, i, out_sel + out_cnt);
    }
    for (; i < count; ++i) {
        if (EvalCompInt64(lhs[i], rhs[i], op)) {
            out_sel[out_cnt++] = static_cast<uint16_t>(i);
        }
    }
    return out_cnt;
}

__attribute__((target("avx2"))) size_t FilterCompareInt64Const_Avx2(
    const int64_t* lhs, int64_t rhs_const, size_t count, opt::CompOp op, uint16_t* out_sel,
    const uint16_t* in_sel) noexcept {
    if (in_sel != nullptr) {
        return FilterCompareInt64Const_Scalar(lhs, rhs_const, count, op, out_sel, in_sel);
    }
    const __m256i vb = _mm256_set1_epi64x(rhs_const);
    size_t out_cnt = 0;
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lhs + i));
        __m256i cmp = Avx2CmpInt64(va, vb, op);
        int mask = _mm256_movemask_pd(_mm256_castsi256_pd(cmp));
        out_cnt += Avx2Compact4(mask, i, out_sel + out_cnt);
    }
    for (; i < count; ++i) {
        if (EvalCompInt64(lhs[i], rhs_const, op)) {
            out_sel[out_cnt++] = static_cast<uint16_t>(i);
        }
    }
    return out_cnt;
}

__attribute__((target("avx2"))) size_t FilterCompareFloat64_Avx2(const double* lhs,
                                                                 const double* rhs, size_t count,
                                                                 opt::CompOp op, uint16_t* out_sel,
                                                                 const uint16_t* in_sel) noexcept {
    if (in_sel != nullptr) {
        return FilterCompareFloat64_Scalar(lhs, rhs, count, op, out_sel, in_sel);
    }
    size_t out_cnt = 0;
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256d va = _mm256_loadu_pd(lhs + i);
        __m256d vb = _mm256_loadu_pd(rhs + i);
        __m256d cmp = Avx2CmpFloat64(va, vb, op);
        int mask = _mm256_movemask_pd(cmp);
        out_cnt += Avx2Compact4(mask, i, out_sel + out_cnt);
    }
    for (; i < count; ++i) {
        if (EvalCompFloat64(lhs[i], rhs[i], op)) {
            out_sel[out_cnt++] = static_cast<uint16_t>(i);
        }
    }
    return out_cnt;
}

__attribute__((target("avx2"))) size_t FilterCompareFloat64Const_Avx2(
    const double* lhs, double rhs_const, size_t count, opt::CompOp op, uint16_t* out_sel,
    const uint16_t* in_sel) noexcept {
    if (in_sel != nullptr) {
        return FilterCompareFloat64Const_Scalar(lhs, rhs_const, count, op, out_sel, in_sel);
    }
    const __m256d vb = _mm256_set1_pd(rhs_const);
    size_t out_cnt = 0;
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256d va = _mm256_loadu_pd(lhs + i);
        __m256d cmp = Avx2CmpFloat64(va, vb, op);
        int mask = _mm256_movemask_pd(cmp);
        out_cnt += Avx2Compact4(mask, i, out_sel + out_cnt);
    }
    for (; i < count; ++i) {
        if (EvalCompFloat64(lhs[i], rhs_const, op)) {
            out_sel[out_cnt++] = static_cast<uint16_t>(i);
        }
    }
    return out_cnt;
}

__attribute__((target("avx2"))) void ArithInt64_Avx2(const int64_t* lhs, const int64_t* rhs,
                                                     int64_t* out, size_t count,
                                                     opt::ArithOp op) noexcept {
    if (op == opt::ArithOp::kDiv) {
        ArithInt64_Scalar(lhs, rhs, out, count, op);
        return;
    }
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lhs + i));
        __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rhs + i));
        __m256i res;
        if (op == opt::ArithOp::kAdd) {
            res = _mm256_add_epi64(va, vb);
        } else if (op == opt::ArithOp::kSub) {
            res = _mm256_sub_epi64(va, vb);
        } else {
            res = Avx2MulEpi64(va, vb);
        }
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i), res);
    }
    if (i < count) {
        ArithInt64_Scalar(lhs + i, rhs + i, out + i, count - i, op);
    }
}

__attribute__((target("avx2"))) void ArithInt64Const_Avx2(const int64_t* lhs, int64_t rhs_const,
                                                          int64_t* out, size_t count,
                                                          opt::ArithOp op) noexcept {
    if (op == opt::ArithOp::kDiv) {
        ArithInt64Const_Scalar(lhs, rhs_const, out, count, op);
        return;
    }
    const __m256i vb = _mm256_set1_epi64x(rhs_const);
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lhs + i));
        __m256i res;
        if (op == opt::ArithOp::kAdd) {
            res = _mm256_add_epi64(va, vb);
        } else if (op == opt::ArithOp::kSub) {
            res = _mm256_sub_epi64(va, vb);
        } else {
            res = Avx2MulEpi64(va, vb);
        }
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i), res);
    }
    if (i < count) {
        ArithInt64Const_Scalar(lhs + i, rhs_const, out + i, count - i, op);
    }
}

__attribute__((target("avx2"))) void ArithFloat64_Avx2(const double* lhs, const double* rhs,
                                                       double* out, size_t count,
                                                       opt::ArithOp op) noexcept {
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256d va = _mm256_loadu_pd(lhs + i);
        __m256d vb = _mm256_loadu_pd(rhs + i);
        __m256d res = _mm256_setzero_pd();
        switch (op) {
            case opt::ArithOp::kAdd:
                res = _mm256_add_pd(va, vb);
                break;
            case opt::ArithOp::kSub:
                res = _mm256_sub_pd(va, vb);
                break;
            case opt::ArithOp::kMul:
                res = _mm256_mul_pd(va, vb);
                break;
            case opt::ArithOp::kDiv:
                res = _mm256_div_pd(va, vb);
                break;
        }
        _mm256_storeu_pd(out + i, res);
    }
    if (i < count) {
        ArithFloat64_Scalar(lhs + i, rhs + i, out + i, count - i, op);
    }
}

__attribute__((target("avx2"))) void ArithFloat64Const_Avx2(const double* lhs, double rhs_const,
                                                            double* out, size_t count,
                                                            opt::ArithOp op) noexcept {
    const __m256d vb = _mm256_set1_pd(rhs_const);
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256d va = _mm256_loadu_pd(lhs + i);
        __m256d res = _mm256_setzero_pd();
        switch (op) {
            case opt::ArithOp::kAdd:
                res = _mm256_add_pd(va, vb);
                break;
            case opt::ArithOp::kSub:
                res = _mm256_sub_pd(va, vb);
                break;
            case opt::ArithOp::kMul:
                res = _mm256_mul_pd(va, vb);
                break;
            case opt::ArithOp::kDiv:
                res = _mm256_div_pd(va, vb);
                break;
        }
        _mm256_storeu_pd(out + i, res);
    }
    if (i < count) {
        ArithFloat64Const_Scalar(lhs + i, rhs_const, out + i, count - i, op);
    }
}

__attribute__((target("avx2"))) void HashInt64_Avx2(const int64_t* keys, uint64_t* out_hashes,
                                                    size_t count) noexcept {
    const __m256i c1 = _mm256_set1_epi64x(static_cast<int64_t>(0xff51afd7ed558ccdULL));
    const __m256i c2 = _mm256_set1_epi64x(static_cast<int64_t>(0xc4ceb9fe1a85ec53ULL));
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256i k = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(keys + i));
        k = _mm256_xor_si256(k, _mm256_srli_epi64(k, 33));
        k = Avx2MulEpi64(k, c1);
        k = _mm256_xor_si256(k, _mm256_srli_epi64(k, 33));
        k = Avx2MulEpi64(k, c2);
        k = _mm256_xor_si256(k, _mm256_srli_epi64(k, 33));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out_hashes + i), k);
    }
    if (i < count) {
        HashInt64_Scalar(keys + i, out_hashes + i, count - i);
    }
}

// ============================================================================
// AVX-512 Implementations
// ============================================================================

__attribute__((target("avx512f,avx512dq"))) inline __mmask8 Avx512CmpInt64(__m512i a, __m512i b,
                                                                           opt::CompOp op) noexcept {
    switch (op) {
        case opt::CompOp::kEq:
            return _mm512_cmpeq_epi64_mask(a, b);
        case opt::CompOp::kNe:
            return _mm512_cmpneq_epi64_mask(a, b);
        case opt::CompOp::kLt:
            return _mm512_cmplt_epi64_mask(a, b);
        case opt::CompOp::kLe:
            return _mm512_cmple_epi64_mask(a, b);
        case opt::CompOp::kGt:
            return _mm512_cmpgt_epi64_mask(a, b);
        case opt::CompOp::kGe:
            return _mm512_cmpge_epi64_mask(a, b);
    }
    return 0;
}

__attribute__((target("avx512f,avx512dq"))) inline __mmask8 Avx512CmpFloat64(__m512d a, __m512d b,
                                                                             opt::CompOp op) noexcept {
    switch (op) {
        case opt::CompOp::kEq:
            return _mm512_cmp_pd_mask(a, b, _CMP_EQ_OQ);
        case opt::CompOp::kNe:
            return _mm512_cmp_pd_mask(a, b, _CMP_NEQ_UQ);
        case opt::CompOp::kLt:
            return _mm512_cmp_pd_mask(a, b, _CMP_LT_OQ);
        case opt::CompOp::kLe:
            return _mm512_cmp_pd_mask(a, b, _CMP_LE_OQ);
        case opt::CompOp::kGt:
            return _mm512_cmp_pd_mask(a, b, _CMP_GT_OQ);
        case opt::CompOp::kGe:
            return _mm512_cmp_pd_mask(a, b, _CMP_GE_OQ);
    }
    return 0;
}

__attribute__((target("avx512f,avx512dq"))) inline size_t Avx512Compact8(__mmask8 mask,
                                                                         size_t base_idx,
                                                                         uint16_t* out_sel) noexcept {
    const int lo = static_cast<int>(mask & 0x0F);
    const int hi = static_cast<int>((mask >> 4) & 0x0F);
    size_t n = 0;
    {
        const __m128i offsets =
            _mm_loadl_epi64(reinterpret_cast<const __m128i*>(kMask4Table.indices[lo]));
        const __m128i base_v = _mm_set1_epi16(static_cast<int16_t>(base_idx));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out_sel), _mm_add_epi16(offsets, base_v));
        n += kMask4Table.counts[lo];
    }
    {
        const __m128i offsets =
            _mm_loadl_epi64(reinterpret_cast<const __m128i*>(kMask4Table.indices[hi]));
        const __m128i base_v = _mm_set1_epi16(static_cast<int16_t>(base_idx + 4));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out_sel + n), _mm_add_epi16(offsets, base_v));
        n += kMask4Table.counts[hi];
    }
    return n;
}

__attribute__((target("avx512f,avx512dq"))) size_t FilterCompareInt64_Avx512(
    const int64_t* lhs, const int64_t* rhs, size_t count, opt::CompOp op, uint16_t* out_sel,
    const uint16_t* in_sel) noexcept {
    if (in_sel != nullptr) {
        return FilterCompareInt64_Scalar(lhs, rhs, count, op, out_sel, in_sel);
    }
    size_t out_cnt = 0;
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m512i va = _mm512_loadu_si512(lhs + i);
        __m512i vb = _mm512_loadu_si512(rhs + i);
        __mmask8 mask = Avx512CmpInt64(va, vb, op);
        out_cnt += Avx512Compact8(mask, i, out_sel + out_cnt);
    }
    for (; i < count; ++i) {
        if (EvalCompInt64(lhs[i], rhs[i], op)) {
            out_sel[out_cnt++] = static_cast<uint16_t>(i);
        }
    }
    return out_cnt;
}

__attribute__((target("avx512f,avx512dq"))) size_t FilterCompareInt64Const_Avx512(
    const int64_t* lhs, int64_t rhs_const, size_t count, opt::CompOp op, uint16_t* out_sel,
    const uint16_t* in_sel) noexcept {
    if (in_sel != nullptr) {
        return FilterCompareInt64Const_Scalar(lhs, rhs_const, count, op, out_sel, in_sel);
    }
    const __m512i vb = _mm512_set1_epi64(rhs_const);
    size_t out_cnt = 0;
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m512i va = _mm512_loadu_si512(lhs + i);
        __mmask8 mask = Avx512CmpInt64(va, vb, op);
        out_cnt += Avx512Compact8(mask, i, out_sel + out_cnt);
    }
    for (; i < count; ++i) {
        if (EvalCompInt64(lhs[i], rhs_const, op)) {
            out_sel[out_cnt++] = static_cast<uint16_t>(i);
        }
    }
    return out_cnt;
}

__attribute__((target("avx512f,avx512dq"))) size_t FilterCompareFloat64_Avx512(
    const double* lhs, const double* rhs, size_t count, opt::CompOp op, uint16_t* out_sel,
    const uint16_t* in_sel) noexcept {
    if (in_sel != nullptr) {
        return FilterCompareFloat64_Scalar(lhs, rhs, count, op, out_sel, in_sel);
    }
    size_t out_cnt = 0;
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m512d va = _mm512_loadu_pd(lhs + i);
        __m512d vb = _mm512_loadu_pd(rhs + i);
        __mmask8 mask = Avx512CmpFloat64(va, vb, op);
        out_cnt += Avx512Compact8(mask, i, out_sel + out_cnt);
    }
    for (; i < count; ++i) {
        if (EvalCompFloat64(lhs[i], rhs[i], op)) {
            out_sel[out_cnt++] = static_cast<uint16_t>(i);
        }
    }
    return out_cnt;
}

__attribute__((target("avx512f,avx512dq"))) size_t FilterCompareFloat64Const_Avx512(
    const double* lhs, double rhs_const, size_t count, opt::CompOp op, uint16_t* out_sel,
    const uint16_t* in_sel) noexcept {
    if (in_sel != nullptr) {
        return FilterCompareFloat64Const_Scalar(lhs, rhs_const, count, op, out_sel, in_sel);
    }
    const __m512d vb = _mm512_set1_pd(rhs_const);
    size_t out_cnt = 0;
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m512d va = _mm512_loadu_pd(lhs + i);
        __mmask8 mask = Avx512CmpFloat64(va, vb, op);
        out_cnt += Avx512Compact8(mask, i, out_sel + out_cnt);
    }
    for (; i < count; ++i) {
        if (EvalCompFloat64(lhs[i], rhs_const, op)) {
            out_sel[out_cnt++] = static_cast<uint16_t>(i);
        }
    }
    return out_cnt;
}

__attribute__((target("avx512f,avx512dq"))) void ArithInt64_Avx512(const int64_t* lhs,
                                                                   const int64_t* rhs, int64_t* out,
                                                                   size_t count,
                                                                   opt::ArithOp op) noexcept {
    if (op == opt::ArithOp::kDiv) {
        ArithInt64_Scalar(lhs, rhs, out, count, op);
        return;
    }
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m512i va = _mm512_loadu_si512(lhs + i);
        __m512i vb = _mm512_loadu_si512(rhs + i);
        __m512i res;
        if (op == opt::ArithOp::kAdd) {
            res = _mm512_add_epi64(va, vb);
        } else if (op == opt::ArithOp::kSub) {
            res = _mm512_sub_epi64(va, vb);
        } else {
            res = _mm512_mullo_epi64(va, vb);
        }
        _mm512_storeu_si512(out + i, res);
    }
    if (i < count) {
        ArithInt64_Scalar(lhs + i, rhs + i, out + i, count - i, op);
    }
}

__attribute__((target("avx512f,avx512dq"))) void ArithInt64Const_Avx512(const int64_t* lhs,
                                                                        int64_t rhs_const,
                                                                        int64_t* out, size_t count,
                                                                        opt::ArithOp op) noexcept {
    if (op == opt::ArithOp::kDiv) {
        ArithInt64Const_Scalar(lhs, rhs_const, out, count, op);
        return;
    }
    const __m512i vb = _mm512_set1_epi64(rhs_const);
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m512i va = _mm512_loadu_si512(lhs + i);
        __m512i res;
        if (op == opt::ArithOp::kAdd) {
            res = _mm512_add_epi64(va, vb);
        } else if (op == opt::ArithOp::kSub) {
            res = _mm512_sub_epi64(va, vb);
        } else {
            res = _mm512_mullo_epi64(va, vb);
        }
        _mm512_storeu_si512(out + i, res);
    }
    if (i < count) {
        ArithInt64Const_Scalar(lhs + i, rhs_const, out + i, count - i, op);
    }
}

__attribute__((target("avx512f,avx512dq"))) void ArithFloat64_Avx512(const double* lhs,
                                                                     const double* rhs, double* out,
                                                                     size_t count,
                                                                     opt::ArithOp op) noexcept {
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m512d va = _mm512_loadu_pd(lhs + i);
        __m512d vb = _mm512_loadu_pd(rhs + i);
        __m512d res = _mm512_setzero_pd();
        switch (op) {
            case opt::ArithOp::kAdd:
                res = _mm512_add_pd(va, vb);
                break;
            case opt::ArithOp::kSub:
                res = _mm512_sub_pd(va, vb);
                break;
            case opt::ArithOp::kMul:
                res = _mm512_mul_pd(va, vb);
                break;
            case opt::ArithOp::kDiv:
                res = _mm512_div_pd(va, vb);
                break;
        }
        _mm512_storeu_pd(out + i, res);
    }
    if (i < count) {
        ArithFloat64_Scalar(lhs + i, rhs + i, out + i, count - i, op);
    }
}

__attribute__((target("avx512f,avx512dq"))) void ArithFloat64Const_Avx512(
    const double* lhs, double rhs_const, double* out, size_t count, opt::ArithOp op) noexcept {
    const __m512d vb = _mm512_set1_pd(rhs_const);
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m512d va = _mm512_loadu_pd(lhs + i);
        __m512d res = _mm512_setzero_pd();
        switch (op) {
            case opt::ArithOp::kAdd:
                res = _mm512_add_pd(va, vb);
                break;
            case opt::ArithOp::kSub:
                res = _mm512_sub_pd(va, vb);
                break;
            case opt::ArithOp::kMul:
                res = _mm512_mul_pd(va, vb);
                break;
            case opt::ArithOp::kDiv:
                res = _mm512_div_pd(va, vb);
                break;
        }
        _mm512_storeu_pd(out + i, res);
    }
    if (i < count) {
        ArithFloat64Const_Scalar(lhs + i, rhs_const, out + i, count - i, op);
    }
}

__attribute__((target("avx512f,avx512dq"))) void HashInt64_Avx512(const int64_t* keys,
                                                                  uint64_t* out_hashes,
                                                                  size_t count) noexcept {
    const __m512i c1 = _mm512_set1_epi64(static_cast<int64_t>(0xff51afd7ed558ccdULL));
    const __m512i c2 = _mm512_set1_epi64(static_cast<int64_t>(0xc4ceb9fe1a85ec53ULL));
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m512i k = _mm512_loadu_si512(keys + i);
        k = _mm512_xor_si512(k, _mm512_srli_epi64(k, 33));
        k = _mm512_mullo_epi64(k, c1);
        k = _mm512_xor_si512(k, _mm512_srli_epi64(k, 33));
        k = _mm512_mullo_epi64(k, c2);
        k = _mm512_xor_si512(k, _mm512_srli_epi64(k, 33));
        _mm512_storeu_si512(out_hashes + i, k);
    }
    if (i < count) {
        HashInt64_Scalar(keys + i, out_hashes + i, count - i);
    }
}

__attribute__((target("avx512f,avx512dq"))) int64_t ReduceSumInt64_Avx512(const int64_t* data,
                                                                        size_t count) noexcept {
    __m512i acc = _mm512_setzero_si512();
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        acc = _mm512_add_epi64(acc, _mm512_loadu_si512(data + i));
    }
    alignas(64) int64_t lanes[8];
    _mm512_store_si512(lanes, acc);
    int64_t sum = 0;
    for (int l = 0; l < 8; ++l) sum += lanes[l];
    for (; i < count; ++i) sum += data[i];
    return sum;
}

__attribute__((target("avx2"))) int64_t ReduceSumInt64_Avx2(const int64_t* data,
                                                            size_t count) noexcept {
    __m256i acc = _mm256_setzero_si256();
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        acc = _mm256_add_epi64(acc, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)));
    }
    alignas(32) int64_t lanes[4];
    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), acc);
    int64_t sum = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    for (; i < count; ++i) sum += data[i];
    return sum;
}

#endif  // VEC_X86_64

}  // namespace

SimdBackend DetectCpuBackend() noexcept {
#if VEC_X86_64 && (defined(__GNUC__) || defined(__clang__))
    if (__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512dq")) {
        return SimdBackend::kAvx512;
    }
    if (__builtin_cpu_supports("avx2")) {
        return SimdBackend::kAvx2;
    }
#endif
    return SimdBackend::kScalar;
}

SimdBackend ActiveBackend() noexcept {
    int forced = g_forced_backend.load(std::memory_order_relaxed);
    if (forced >= 0) {
        return static_cast<SimdBackend>(forced);
    }
    static const SimdBackend detected = DetectCpuBackend();
    return detected;
}

void SetForcedBackend(std::optional<SimdBackend> backend) noexcept {
    if (backend.has_value()) {
        g_forced_backend.store(static_cast<int>(*backend), std::memory_order_relaxed);
    } else {
        g_forced_backend.store(-1, std::memory_order_relaxed);
    }
}

const char* BackendName(SimdBackend backend) noexcept {
    switch (backend) {
        case SimdBackend::kScalar:
            return "Scalar";
        case SimdBackend::kAvx2:
            return "AVX2";
        case SimdBackend::kAvx512:
            return "AVX-512";
    }
    return "Unknown";
}

size_t FilterCompareInt64(const int64_t* lhs, const int64_t* rhs, size_t count, opt::CompOp op,
                          uint16_t* out_sel, const uint16_t* in_sel) noexcept {
    switch (ActiveBackend()) {
#if VEC_X86_64
        case SimdBackend::kAvx512:
            return FilterCompareInt64_Avx512(lhs, rhs, count, op, out_sel, in_sel);
        case SimdBackend::kAvx2:
            return FilterCompareInt64_Avx2(lhs, rhs, count, op, out_sel, in_sel);
#endif
        default:
            return FilterCompareInt64_Scalar(lhs, rhs, count, op, out_sel, in_sel);
    }
}

size_t FilterCompareInt64Const(const int64_t* lhs, int64_t rhs_const, size_t count, opt::CompOp op,
                               uint16_t* out_sel, const uint16_t* in_sel) noexcept {
    switch (ActiveBackend()) {
#if VEC_X86_64
        case SimdBackend::kAvx512:
            return FilterCompareInt64Const_Avx512(lhs, rhs_const, count, op, out_sel, in_sel);
        case SimdBackend::kAvx2:
            return FilterCompareInt64Const_Avx2(lhs, rhs_const, count, op, out_sel, in_sel);
#endif
        default:
            return FilterCompareInt64Const_Scalar(lhs, rhs_const, count, op, out_sel, in_sel);
    }
}

size_t FilterCompareFloat64(const double* lhs, const double* rhs, size_t count, opt::CompOp op,
                            uint16_t* out_sel, const uint16_t* in_sel) noexcept {
    switch (ActiveBackend()) {
#if VEC_X86_64
        case SimdBackend::kAvx512:
            return FilterCompareFloat64_Avx512(lhs, rhs, count, op, out_sel, in_sel);
        case SimdBackend::kAvx2:
            return FilterCompareFloat64_Avx2(lhs, rhs, count, op, out_sel, in_sel);
#endif
        default:
            return FilterCompareFloat64_Scalar(lhs, rhs, count, op, out_sel, in_sel);
    }
}

size_t FilterCompareFloat64Const(const double* lhs, double rhs_const, size_t count, opt::CompOp op,
                                 uint16_t* out_sel, const uint16_t* in_sel) noexcept {
    switch (ActiveBackend()) {
#if VEC_X86_64
        case SimdBackend::kAvx512:
            return FilterCompareFloat64Const_Avx512(lhs, rhs_const, count, op, out_sel, in_sel);
        case SimdBackend::kAvx2:
            return FilterCompareFloat64Const_Avx2(lhs, rhs_const, count, op, out_sel, in_sel);
#endif
        default:
            return FilterCompareFloat64Const_Scalar(lhs, rhs_const, count, op, out_sel, in_sel);
    }
}

void ArithInt64(const int64_t* lhs, const int64_t* rhs, int64_t* out, size_t count,
                opt::ArithOp op) noexcept {
    switch (ActiveBackend()) {
#if VEC_X86_64
        case SimdBackend::kAvx512:
            ArithInt64_Avx512(lhs, rhs, out, count, op);
            return;
        case SimdBackend::kAvx2:
            ArithInt64_Avx2(lhs, rhs, out, count, op);
            return;
#endif
        default:
            ArithInt64_Scalar(lhs, rhs, out, count, op);
            return;
    }
}

void ArithInt64Const(const int64_t* lhs, int64_t rhs_const, int64_t* out, size_t count,
                     opt::ArithOp op) noexcept {
    switch (ActiveBackend()) {
#if VEC_X86_64
        case SimdBackend::kAvx512:
            ArithInt64Const_Avx512(lhs, rhs_const, out, count, op);
            return;
        case SimdBackend::kAvx2:
            ArithInt64Const_Avx2(lhs, rhs_const, out, count, op);
            return;
#endif
        default:
            ArithInt64Const_Scalar(lhs, rhs_const, out, count, op);
            return;
    }
}

void ArithFloat64(const double* lhs, const double* rhs, double* out, size_t count,
                  opt::ArithOp op) noexcept {
    switch (ActiveBackend()) {
#if VEC_X86_64
        case SimdBackend::kAvx512:
            ArithFloat64_Avx512(lhs, rhs, out, count, op);
            return;
        case SimdBackend::kAvx2:
            ArithFloat64_Avx2(lhs, rhs, out, count, op);
            return;
#endif
        default:
            ArithFloat64_Scalar(lhs, rhs, out, count, op);
            return;
    }
}

void ArithFloat64Const(const double* lhs, double rhs_const, double* out, size_t count,
                       opt::ArithOp op) noexcept {
    switch (ActiveBackend()) {
#if VEC_X86_64
        case SimdBackend::kAvx512:
            ArithFloat64Const_Avx512(lhs, rhs_const, out, count, op);
            return;
        case SimdBackend::kAvx2:
            ArithFloat64Const_Avx2(lhs, rhs_const, out, count, op);
            return;
#endif
        default:
            ArithFloat64Const_Scalar(lhs, rhs_const, out, count, op);
            return;
    }
}

void HashInt64(const int64_t* keys, uint64_t* out_hashes, size_t count) noexcept {
    switch (ActiveBackend()) {
#if VEC_X86_64
        case SimdBackend::kAvx512:
            HashInt64_Avx512(keys, out_hashes, count);
            return;
        case SimdBackend::kAvx2:
            HashInt64_Avx2(keys, out_hashes, count);
            return;
#endif
        default:
            HashInt64_Scalar(keys, out_hashes, count);
            return;
    }
}

void HashFloat64(const double* keys, uint64_t* out_hashes, size_t count) noexcept {
    // Normalize -0.0 -> +0.0 into uint64_t buffer then call HashInt64 for SIMD hashing
    for (size_t i = 0; i < count; ++i) {
        double v = (keys[i] == 0.0) ? 0.0 : keys[i];
        std::memcpy(out_hashes + i, &v, sizeof(uint64_t));
    }
    HashInt64(reinterpret_cast<const int64_t*>(out_hashes), out_hashes, count);
}

void CombineHashes(const uint64_t* lhs, const uint64_t* rhs, uint64_t* out,
                   size_t count) noexcept {
    CombineHashes_Scalar(lhs, rhs, out, count);
}

int64_t ReduceSumInt64(const int64_t* data, const uint64_t* validity_words, size_t count,
                       size_t& out_valid_count) noexcept {
    int64_t sum = 0;
    size_t valid = 0;
    if (validity_words == nullptr) {
        out_valid_count = count;
#if VEC_X86_64
        if (ActiveBackend() == SimdBackend::kAvx512) {
            return ReduceSumInt64_Avx512(data, count);
        }
        if (ActiveBackend() == SimdBackend::kAvx2) {
            return ReduceSumInt64_Avx2(data, count);
        }
#endif
        for (size_t i = 0; i < count; ++i) {
            sum += data[i];
        }
        return sum;
    } else {
        for (size_t i = 0; i < count; ++i) {
            if (IsRowValid(validity_words, i)) {
                sum += data[i];
                ++valid;
            }
        }
    }
    out_valid_count = valid;
    return sum;
}

double ReduceSumFloat64(const double* data, const uint64_t* validity_words, size_t count,
                        size_t& out_valid_count) noexcept {
    double sum = 0.0;
    size_t valid = 0;
    if (validity_words == nullptr) {
        valid = count;
        for (size_t i = 0; i < count; ++i) {
            sum += data[i];
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            if (IsRowValid(validity_words, i)) {
                sum += data[i];
                ++valid;
            }
        }
    }
    out_valid_count = valid;
    return sum;
}

int64_t ReduceMinInt64(const int64_t* data, const uint64_t* validity_words, size_t count,
                       size_t& out_valid_count) noexcept {
    int64_t mn = std::numeric_limits<int64_t>::max();
    size_t valid = 0;
    if (validity_words == nullptr) {
        valid = count;
        for (size_t i = 0; i < count; ++i) {
            if (data[i] < mn) mn = data[i];
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            if (IsRowValid(validity_words, i)) {
                if (data[i] < mn) mn = data[i];
                ++valid;
            }
        }
    }
    out_valid_count = valid;
    return mn;
}

int64_t ReduceMaxInt64(const int64_t* data, const uint64_t* validity_words, size_t count,
                       size_t& out_valid_count) noexcept {
    int64_t mx = std::numeric_limits<int64_t>::min();
    size_t valid = 0;
    if (validity_words == nullptr) {
        valid = count;
        for (size_t i = 0; i < count; ++i) {
            if (data[i] > mx) mx = data[i];
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            if (IsRowValid(validity_words, i)) {
                if (data[i] > mx) mx = data[i];
                ++valid;
            }
        }
    }
    out_valid_count = valid;
    return mx;
}

double ReduceMinFloat64(const double* data, const uint64_t* validity_words, size_t count,
                        size_t& out_valid_count) noexcept {
    double mn = std::numeric_limits<double>::infinity();
    size_t valid = 0;
    bool first = true;
    for (size_t i = 0; i < count; ++i) {
        if (IsRowValid(validity_words, i)) {
            if (first || data[i] < mn) {
                mn = data[i];
                first = false;
            }
            ++valid;
        }
    }
    out_valid_count = valid;
    return mn;
}

double ReduceMaxFloat64(const double* data, const uint64_t* validity_words, size_t count,
                        size_t& out_valid_count) noexcept {
    double mx = -std::numeric_limits<double>::infinity();
    size_t valid = 0;
    bool first = true;
    for (size_t i = 0; i < count; ++i) {
        if (IsRowValid(validity_words, i)) {
            if (first || data[i] > mx) {
                mx = data[i];
                first = false;
            }
            ++valid;
        }
    }
    out_valid_count = valid;
    return mx;
}

}  // namespace vec::expr
