#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "vec/storage/table.hpp"

namespace vec::storage {

/// HyperLogLog++ cardinality estimator (p=12, 4096 registers, ~0.65% standard error).
class HyperLogLog {
public:
    static constexpr uint8_t kPrecision = 12;
    static constexpr size_t kNumRegisters = 1ULL << kPrecision;

    HyperLogLog() = default;

    void AddHash(uint64_t hash) noexcept;
    void AddInt64(int64_t v) noexcept;
    void AddFloat64(double v) noexcept;
    void AddString(std::string_view sv) noexcept;
    void AddBool(bool v) noexcept;

    uint64_t Estimate() const noexcept;
    void Merge(const HyperLogLog& other) noexcept;

    static uint64_t HashInt64(int64_t v) noexcept;
    static uint64_t HashFloat64(double v) noexcept;
    static uint64_t HashString(std::string_view sv) noexcept;

private:
    std::array<uint8_t, kNumRegisters> registers_{};
};

struct ColumnStats {
    uint64_t row_count{0};
    uint64_t null_count{0};
    uint64_t ndv{0};
    bool has_min_max{false};
    double min_value{0.0};
    double max_value{0.0};
    std::string min_str;
    std::string max_str;

    double NullFraction() const noexcept {
        return row_count == 0
                   ? 0.0
                   : static_cast<double>(null_count) / static_cast<double>(row_count);
    }
};

struct TableStats {
    uint64_t row_count{0};
    std::vector<ColumnStats> columns;
};

/// Scans a Table's RowGroups to compute exact row_count, null_count, min, max,
/// and NDV (exact set for <= 16,384 distinct values, HyperLogLog++ above).
TableStats AnalyzeTable(const Table& table);

}  // namespace vec::storage
