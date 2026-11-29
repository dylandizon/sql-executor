#pragma once

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>

namespace vec::storage {

/// Converts a civil date (year, month [1..12], day [1..31]) to days since 1970-01-01
/// using Howard Hinnant's civil-from-days algorithm.
constexpr int64_t DaysFromCivil(int64_t y, unsigned m, unsigned d) noexcept {
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? static_cast<unsigned>(-3) : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

/// Converts days since 1970-01-01 back to (year, month, day).
constexpr void CivilFromDays(int64_t z, int64_t& y, unsigned& m, unsigned& d) noexcept {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : static_cast<unsigned>(-9));
    y += (m <= 2) ? 1 : 0;
}

/// Parses 'YYYY-MM-DD' into epoch days since 1970-01-01.
inline int64_t ParseDateEpochDays(std::string_view sv) {
    if (sv.size() < 10 || sv[4] != '-' || sv[7] != '-') {
        throw std::invalid_argument("Invalid date format (expected YYYY-MM-DD): " +
                                    std::string(sv));
    }
    int64_t year = 0;
    unsigned month = 0;
    unsigned day = 0;
    auto [p1, ec1] = std::from_chars(sv.data(), sv.data() + 4, year);
    auto [p2, ec2] = std::from_chars(sv.data() + 5, sv.data() + 7, month);
    auto [p3, ec3] = std::from_chars(sv.data() + 8, sv.data() + 10, day);
    if (ec1 != std::errc{} || ec2 != std::errc{} || ec3 != std::errc{} || month < 1 ||
        month > 12 || day < 1 || day > 31) {
        throw std::invalid_argument("Invalid date values: " + std::string(sv));
    }
    return DaysFromCivil(year, month, day);
}

inline std::string FormatEpochDays(int64_t days) {
    int64_t y = 0;
    unsigned m = 0;
    unsigned d = 0;
    CivilFromDays(days, y, m, d);
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%04lld-%02u-%02u", static_cast<long long>(y), m, d);
    return std::string(buf);
}

inline int64_t ParseInt64(std::string_view sv) {
    int64_t val = 0;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        throw std::invalid_argument("Invalid int64: " + std::string(sv));
    }
    return val;
}

inline double ParseFloat64(std::string_view sv) {
    double val = 0.0;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        throw std::invalid_argument("Invalid float64: " + std::string(sv));
    }
    return val;
}

inline int64_t ParseScaledDecimal(std::string_view sv, int scale = 2) {
    bool neg = false;
    size_t i = 0;
    if (!sv.empty() && (sv[0] == '-' || sv[0] == '+')) {
        neg = (sv[0] == '-');
        i = 1;
    }
    int64_t whole = 0;
    int64_t frac = 0;
    int frac_digits = 0;
    bool seen_dot = false;
    for (; i < sv.size(); ++i) {
        char c = sv[i];
        if (c == '.' && !seen_dot) {
            seen_dot = true;
            continue;
        }
        if (c < '0' || c > '9') {
            throw std::invalid_argument("Invalid decimal: " + std::string(sv));
        }
        if (!seen_dot) {
            whole = whole * 10 + (c - '0');
        } else if (frac_digits < scale) {
            frac = frac * 10 + (c - '0');
            ++frac_digits;
        }
    }
    while (frac_digits < scale) {
        frac *= 10;
        ++frac_digits;
    }
    int64_t factor = 1;
    for (int s = 0; s < scale; ++s) {
        factor *= 10;
    }
    int64_t result = whole * factor + frac;
    return neg ? -result : result;
}

}  // namespace vec::storage
