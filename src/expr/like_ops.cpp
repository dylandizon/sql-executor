#include "vec/expr/like_ops.hpp"

#include <algorithm>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace vec::expr {

namespace {

bool MatchGeneral(std::string_view text, std::string_view pattern) noexcept {
    size_t ti = 0, pi = 0;
    size_t star_p = std::string_view::npos, star_t = 0;
    while (ti < text.size()) {
        if (pi < pattern.size() && (pattern[pi] == '_' || pattern[pi] == text[ti])) {
            ++ti;
            ++pi;
        } else if (pi < pattern.size() && pattern[pi] == '%') {
            star_p = pi++;
            star_t = ti;
        } else if (star_p != std::string_view::npos) {
            pi = star_p + 1;
            ti = ++star_t;
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '%') ++pi;
    return pi == pattern.size();
}

}  // namespace

CompiledLikePattern CompiledLikePattern::Compile(std::string_view pattern) {
    CompiledLikePattern out;
    out.full_pattern.assign(pattern);

    const bool has_underscore = (pattern.find('_') != std::string_view::npos);
    if (!has_underscore) {
        const size_t first_pct = pattern.find('%');
        if (first_pct == std::string_view::npos) {
            out.kind = LikePatternKind::kExact;
            out.literal.assign(pattern);
            return out;
        }
        const size_t last_pct = pattern.rfind('%');
        if (first_pct == pattern.size() - 1) {
            // "abc%"
            out.kind = LikePatternKind::kPrefix;
            out.literal.assign(pattern.substr(0, pattern.size() - 1));
            out.prefix_len = std::min<size_t>(4, out.literal.size());
            if (out.prefix_len > 0) {
                std::memcpy(&out.prefix4, out.literal.data(), out.prefix_len);
            }
            return out;
        }
        if (first_pct == 0 && last_pct == 0) {
            // "%abc"
            out.kind = LikePatternKind::kSuffix;
            out.literal.assign(pattern.substr(1));
            return out;
        }
        if (first_pct == 0 && last_pct == pattern.size() - 1 &&
            pattern.find('%', 1) == last_pct) {
            // "%abc%"
            out.kind = LikePatternKind::kContains;
            out.literal.assign(pattern.substr(1, pattern.size() - 2));
            return out;
        }
    }

    out.kind = LikePatternKind::kGeneral;
    return out;
}

bool CompiledLikePattern::Match(std::string_view text) const noexcept {
    switch (kind) {
        case LikePatternKind::kExact:
            return text == literal;
        case LikePatternKind::kPrefix:
            return text.size() >= literal.size() &&
                   std::memcmp(text.data(), literal.data(), literal.size()) == 0;
        case LikePatternKind::kSuffix:
            return text.size() >= literal.size() &&
                   std::memcmp(text.data() + text.size() - literal.size(), literal.data(),
                               literal.size()) == 0;
        case LikePatternKind::kContains:
            return text.find(literal) != std::string_view::npos;
        case LikePatternKind::kGeneral:
            return MatchGeneral(text, full_pattern);
    }
    return false;
}

bool CompiledLikePattern::MatchView(const vector::StringView& sv) const noexcept {
    if (kind == LikePatternKind::kPrefix) {
        if (sv.length < literal.size()) return false;
        // Fast inline 4-byte prefix check without touching heap pointer
        uint32_t sv_pref = 0;
        std::memcpy(&sv_pref, sv.prefix, prefix_len);
        if (sv_pref != prefix4) return false;
        if (literal.size() <= 4) return true;
        return std::memcmp(sv.DataPtr() + 4, literal.data() + 4, literal.size() - 4) == 0;
    }
    return Match(sv.ToStringView());
}

size_t FilterLikeColumn(const vector::ColumnVector& col, size_t count,
                        const CompiledLikePattern& pat, bool negated,
                        vector::SelectionVector& out_sel,
                        const vector::SelectionVector* in_sel) noexcept {
    uint16_t* dst = out_sel.MutableData();
    size_t matched = 0;
    const bool is_flat = (col.Encoding() == vector::VectorEncoding::kFlat);
    const auto* views = is_flat ? col.Data<vector::StringView>() : nullptr;

    if (in_sel == nullptr) {
        for (size_t i = 0; i < count; ++i) {
            if (!col.IsValid(i)) continue;
            bool m = is_flat ? pat.MatchView(views[i])
                             : pat.MatchView(std::get<vector::StringView>(col.GetValue(i)));
            if (negated) m = !m;
            if (m) dst[matched++] = static_cast<uint16_t>(i);
        }
    } else {
        const size_t n = in_sel->Count();
        for (size_t i = 0; i < n; ++i) {
            const uint16_t row = (*in_sel)[i];
            if (!col.IsValid(row)) continue;
            bool m = is_flat ? pat.MatchView(views[row])
                             : pat.MatchView(std::get<vector::StringView>(col.GetValue(row)));
            if (negated) m = !m;
            if (m) dst[matched++] = row;
        }
    }
    out_sel.SetCount(matched);
    return matched;
}

}  // namespace vec::expr
