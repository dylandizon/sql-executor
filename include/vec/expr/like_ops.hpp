#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "vec/vector/column_vector.hpp"
#include "vec/vector/selection_vector.hpp"
#include "vec/vector/types.hpp"

namespace vec::expr {

enum class LikePatternKind : uint8_t {
    kExact,     // no wildcards
    kPrefix,    // "PROMO%"
    kSuffix,    // "%STEEL"
    kContains,  // "%green%"
    kGeneral,   // arbitrary % and _
};

struct CompiledLikePattern {
    LikePatternKind kind{LikePatternKind::kGeneral};
    std::string literal;       // stripped literal for Exact/Prefix/Suffix/Contains
    std::string full_pattern;  // original pattern for kGeneral
    uint32_t prefix4{0};       // first 4 bytes for fast prefix filter
    size_t prefix_len{0};

    static CompiledLikePattern Compile(std::string_view pattern);
    bool Match(std::string_view text) const noexcept;
    bool MatchView(const vector::StringView& sv) const noexcept;
};

/// Evaluates `CompiledLikePattern` over a `kString` ColumnVector, writing matching row indices
/// into `out_sel` (with SIMD-assisted prefix/memcmp fast path).
size_t FilterLikeColumn(const vector::ColumnVector& col, size_t count,
                        const CompiledLikePattern& pat, bool negated,
                        vector::SelectionVector& out_sel,
                        const vector::SelectionVector* in_sel = nullptr) noexcept;

}  // namespace vec::expr
