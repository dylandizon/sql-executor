#include "vec/storage/stats.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <unordered_set>

namespace vec::storage {

namespace {
inline uint64_t SplitMix64(uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}
}  // namespace

uint64_t HyperLogLog::HashInt64(int64_t v) noexcept {
    return SplitMix64(static_cast<uint64_t>(v));
}

uint64_t HyperLogLog::HashFloat64(double v) noexcept {
    if (v == 0.0) {
        v = 0.0;  // normalize -0.0
    }
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return SplitMix64(bits);
}

uint64_t HyperLogLog::HashString(std::string_view sv) noexcept {
    // FNV-1a 64-bit followed by SplitMix64 finalizer
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : sv) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return SplitMix64(h);
}

void HyperLogLog::AddHash(uint64_t hash) noexcept {
    const uint64_t idx = hash >> (64 - kPrecision);
    const uint64_t w = (hash << kPrecision) | (1ULL << (kPrecision - 1));
    const uint8_t rho = static_cast<uint8_t>(std::countl_zero(w) + 1);
    if (rho > registers_[idx]) {
        registers_[idx] = rho;
    }
}

void HyperLogLog::AddInt64(int64_t v) noexcept { AddHash(HashInt64(v)); }
void HyperLogLog::AddFloat64(double v) noexcept { AddHash(HashFloat64(v)); }
void HyperLogLog::AddString(std::string_view sv) noexcept { AddHash(HashString(sv)); }
void HyperLogLog::AddBool(bool v) noexcept { AddHash(HashInt64(v ? 1 : 0)); }

uint64_t HyperLogLog::Estimate() const noexcept {
    constexpr double kAlphaM = 0.7213 / (1.0 + 1.079 / static_cast<double>(kNumRegisters));
    double sum_inv = 0.0;
    size_t zeros = 0;
    for (uint8_t r : registers_) {
        sum_inv += std::ldexp(1.0, -static_cast<int>(r));
        if (r == 0) {
            ++zeros;
        }
    }
    const double m = static_cast<double>(kNumRegisters);
    double est = kAlphaM * m * m / sum_inv;
    if (est <= 2.5 * m && zeros > 0) {
        // Linear counting for small cardinalities
        est = m * std::log(m / static_cast<double>(zeros));
    }
    return static_cast<uint64_t>(std::llround(est));
}

void HyperLogLog::Merge(const HyperLogLog& other) noexcept {
    for (size_t i = 0; i < kNumRegisters; ++i) {
        registers_[i] = std::max(registers_[i], other.registers_[i]);
    }
}

TableStats AnalyzeTable(const Table& table) {
    constexpr size_t kExactNdvThreshold = 16384;
    const size_t ncols = table.Schema().columns.size();

    TableStats stats;
    stats.row_count = table.RowCount();
    stats.columns.resize(ncols);

    std::vector<std::unordered_set<uint64_t>> exact_sets(ncols);
    std::vector<HyperLogLog> hlls(ncols);
    std::vector<bool> use_hll(ncols, false);

    for (size_t c = 0; c < ncols; ++c) {
        stats.columns[c].row_count = table.RowCount();
    }

    for (size_t g = 0; g < table.RowGroupCount(); ++g) {
        const auto& rg = table.GetRowGroup(g);
        const size_t rc = rg.RowCount();

        for (size_t c = 0; c < ncols; ++c) {
            const auto& col = rg.Column(c);
            auto& cs = stats.columns[c];
            cs.null_count += col.zone_map.null_count;

            if (col.zone_map.has_min_max) {
                if (!cs.has_min_max) {
                    cs.has_min_max = true;
                    cs.min_value = col.zone_map.min_f64;
                    cs.max_value = col.zone_map.max_f64;
                    cs.min_str = col.zone_map.min_str;
                    cs.max_str = col.zone_map.max_str;
                } else {
                    cs.min_value = std::min(cs.min_value, col.zone_map.min_f64);
                    cs.max_value = std::max(cs.max_value, col.zone_map.max_f64);
                    if (col.type == vector::DataType::kString) {
                        if (col.zone_map.min_str < cs.min_str) {
                            cs.min_str = col.zone_map.min_str;
                        }
                        if (col.zone_map.max_str > cs.max_str) {
                            cs.max_str = col.zone_map.max_str;
                        }
                    }
                }
            }

            auto record_hash = [&](uint64_t h) {
                if (!use_hll[c]) {
                    exact_sets[c].insert(h);
                    if (exact_sets[c].size() > kExactNdvThreshold) {
                        for (uint64_t existing : exact_sets[c]) {
                            hlls[c].AddHash(existing);
                        }
                        exact_sets[c].clear();
                        use_hll[c] = true;
                    }
                } else {
                    hlls[c].AddHash(h);
                }
            };

            const bool all_valid = col.validity.IsAllValid();
            switch (col.type) {
                case vector::DataType::kInt64: {
                    const auto* data = col.buffer.As<int64_t>();
                    for (size_t r = 0; r < rc; ++r) {
                        if (all_valid || col.validity.IsValid(r)) {
                            record_hash(HyperLogLog::HashInt64(data[r]));
                        }
                    }
                    break;
                }
                case vector::DataType::kFloat64: {
                    const auto* data = col.buffer.As<double>();
                    for (size_t r = 0; r < rc; ++r) {
                        if (all_valid || col.validity.IsValid(r)) {
                            record_hash(HyperLogLog::HashFloat64(data[r]));
                        }
                    }
                    break;
                }
                case vector::DataType::kBool: {
                    const auto* data = col.buffer.As<uint8_t>();
                    for (size_t r = 0; r < rc; ++r) {
                        if (all_valid || col.validity.IsValid(r)) {
                            record_hash(HyperLogLog::HashInt64(data[r] ? 1 : 0));
                        }
                    }
                    break;
                }
                case vector::DataType::kString: {
                    const auto* data = col.buffer.As<vector::StringView>();
                    for (size_t r = 0; r < rc; ++r) {
                        if (all_valid || col.validity.IsValid(r)) {
                            record_hash(HyperLogLog::HashString(data[r].ToStringView()));
                        }
                    }
                    break;
                }
            }
        }
    }

    for (size_t c = 0; c < ncols; ++c) {
        if (use_hll[c]) {
            stats.columns[c].ndv = hlls[c].Estimate();
        } else {
            stats.columns[c].ndv = exact_sets[c].size();
        }
    }

    return stats;
}

}  // namespace vec::storage
