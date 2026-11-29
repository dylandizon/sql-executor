#pragma once

#include <algorithm>
#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory_resource>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

#include "opt/common/types.hpp"

namespace vec::vector {

#ifndef VEC_VECTOR_SIZE
#define VEC_VECTOR_SIZE 1024
#endif
inline constexpr size_t kVectorSize = VEC_VECTOR_SIZE;
inline constexpr size_t kCacheLineAlignment = 64;

enum class DataType : uint8_t {
    kInt64 = 0,
    kFloat64 = 1,
    kString = 2,
    kBool = 3,
};

constexpr opt::DataType ToOptDataType(DataType t) noexcept {
    switch (t) {
        case DataType::kInt64:
            return opt::DataType::kInt64;
        case DataType::kFloat64:
            return opt::DataType::kFloat64;
        case DataType::kString:
            return opt::DataType::kString;
        case DataType::kBool:
            return opt::DataType::kBool;
    }
    return opt::DataType::kInt64;
}

constexpr DataType FromOptDataType(opt::DataType t) noexcept {
    switch (t) {
        case opt::DataType::kInt64:
            return DataType::kInt64;
        case opt::DataType::kFloat64:
            return DataType::kFloat64;
        case opt::DataType::kString:
            return DataType::kString;
        case opt::DataType::kBool:
            return DataType::kBool;
    }
    return DataType::kInt64;
}

inline const char* DataTypeName(DataType t) noexcept {
    switch (t) {
        case DataType::kInt64:
            return "INT64";
        case DataType::kFloat64:
            return "FLOAT64";
        case DataType::kString:
            return "STRING";
        case DataType::kBool:
            return "BOOL";
    }
    return "UNKNOWN";
}

enum class VectorEncoding : uint8_t {
    kFlat = 0,
    kConstant = 1,
    kDictionary = 2,
};

/// 16-byte German-style StringView:
/// - Strings <= 12 bytes are stored completely inline (4-byte prefix + 8-byte suffix).
/// - Strings > 12 bytes store the 4-byte prefix inline and a pointer to the full buffer.
struct StringView {
    static constexpr uint32_t kInlineLimit = 12;
    static constexpr uint32_t kPrefixBytes = 4;
    static constexpr uint32_t kInlineSuffixBytes = 8;

    uint32_t length{0};
    char prefix[kPrefixBytes]{};
    union Data {
        char inline_suffix[kInlineSuffixBytes]{};
        const char* ptr;
    } data{};

    constexpr StringView() noexcept = default;

    /// Constructs an inline StringView from a string_view of length <= 12.
    static StringView MakeInline(std::string_view sv) noexcept {
        assert(sv.size() <= kInlineLimit && "MakeInline requires string <= 12 bytes");
        StringView result;
        result.length = static_cast<uint32_t>(sv.size());
        const size_t prefix_len = std::min<size_t>(sv.size(), kPrefixBytes);
        if (prefix_len > 0) {
            std::memcpy(result.prefix, sv.data(), prefix_len);
        }
        if (sv.size() > kPrefixBytes) {
            const size_t suffix_len = std::min<size_t>(sv.size() - kPrefixBytes, kInlineSuffixBytes);
            std::memcpy(result.data.inline_suffix, sv.data() + kPrefixBytes, suffix_len);
        }
        return result;
    }

    /// Constructs a StringView, copying bytes into `arena` only if length > 12.
    static StringView FromString(std::string_view sv, std::pmr::memory_resource* arena) {
        if (sv.size() <= kInlineLimit) {
            return MakeInline(sv);
        }
        StringView result;
        result.length = static_cast<uint32_t>(sv.size());
        std::memcpy(result.prefix, sv.data(), kPrefixBytes);
        auto* buf = static_cast<char*>(arena->allocate(sv.size(), alignof(char)));
        std::memcpy(buf, sv.data(), sv.size());
        result.data.ptr = buf;
        return result;
    }

    /// Constructs a non-owning StringView referencing an existing external buffer.
    static StringView FromExternal(std::string_view sv) noexcept {
        if (sv.size() <= kInlineLimit) {
            return MakeInline(sv);
        }
        StringView result;
        result.length = static_cast<uint32_t>(sv.size());
        std::memcpy(result.prefix, sv.data(), kPrefixBytes);
        result.data.ptr = sv.data();
        return result;
    }

    constexpr bool IsInline() const noexcept { return length <= kInlineLimit; }
    constexpr uint32_t Size() const noexcept { return length; }
    constexpr bool Empty() const noexcept { return length == 0; }

    const char* DataPtr() const noexcept { return IsInline() ? prefix : data.ptr; }

    std::string_view ToStringView() const noexcept {
        if (IsInline()) {
            // Note: prefix[4] and data.inline_suffix[8] are adjacent in memory
            // only if there is no padding, which we static_assert below, OR we can
            // handle <= 4 vs > 4 safely. Using prefix directly when <= 4 and
            // checking layout: length (4) + prefix (4) + union (8) has 0 padding.
            return std::string_view(prefix, length);
        }
        return std::string_view(data.ptr, length);
    }

    std::string ToString() const { return std::string(ToStringView()); }

    bool operator==(const StringView& other) const noexcept {
        if (length != other.length) {
            return false;
        }
        if (std::memcmp(prefix, other.prefix, kPrefixBytes) != 0) {
            return false;
        }
        if (IsInline()) {
            return std::memcmp(data.inline_suffix, other.data.inline_suffix, kInlineSuffixBytes) == 0;
        }
        return std::memcmp(data.ptr + kPrefixBytes, other.data.ptr + kPrefixBytes,
                           length - kPrefixBytes) == 0;
    }

    std::strong_ordering operator<=>(const StringView& other) const noexcept {
        const uint32_t min_len = std::min(length, other.length);
        const uint32_t prefix_cmp_len = std::min(min_len, kPrefixBytes);
        if (prefix_cmp_len > 0) {
            const int pcmp = std::memcmp(prefix, other.prefix, prefix_cmp_len);
            if (pcmp != 0) {
                return pcmp < 0 ? std::strong_ordering::less : std::strong_ordering::greater;
            }
        }
        if (min_len > kPrefixBytes) {
            const char* lhs_rest = IsInline() ? data.inline_suffix : (data.ptr + kPrefixBytes);
            const char* rhs_rest =
                other.IsInline() ? other.data.inline_suffix : (other.data.ptr + kPrefixBytes);
            const int rcmp = std::memcmp(lhs_rest, rhs_rest, min_len - kPrefixBytes);
            if (rcmp != 0) {
                return rcmp < 0 ? std::strong_ordering::less : std::strong_ordering::greater;
            }
        }
        return length <=> other.length;
    }
};

static_assert(sizeof(StringView) == 16, "StringView must be exactly 16 bytes");
static_assert(offsetof(StringView, data) == 8, "inline_suffix must immediately follow prefix");
static_assert(std::is_trivially_copyable_v<StringView>, "StringView must be trivially copyable");

constexpr size_t DataTypeSize(DataType t) noexcept {
    switch (t) {
        case DataType::kInt64:
            return sizeof(int64_t);
        case DataType::kFloat64:
            return sizeof(double);
        case DataType::kString:
            return sizeof(StringView);
        case DataType::kBool:
            return sizeof(uint8_t);
    }
    return 0;
}

using ScalarValue = std::variant<std::monostate, bool, int64_t, double, StringView>;

}  // namespace vec::vector
