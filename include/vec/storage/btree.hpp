#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "vec/storage/table.hpp"

namespace vec::storage {

struct RowId {
    uint32_t rg_idx{0};
    uint32_t row_idx{0};

    constexpr auto operator<=>(const RowId&) const noexcept = default;
};

/// In-memory cache-conscious B+-Tree keyed on int64_t, storing RowIds in sorted key order.
class BPlusTree {
public:
    static constexpr size_t kOrder = 64;  // Max keys per node

    BPlusTree() = default;

    void Clear();
    void Insert(int64_t key, RowId row_id);

    /// Bulk-builds the index from a Table column (INT64 / DATE / BOOL).
    void BuildFromTable(const Table& table, size_t col_idx);

    void PointLookup(int64_t key, std::vector<RowId>& out) const;
    void RangeLookup(int64_t lo, bool lo_inclusive, int64_t hi, bool hi_inclusive,
                     std::vector<RowId>& out) const;

    size_t Size() const noexcept { return total_entries_; }

private:
    struct Entry {
        int64_t key;
        RowId row_id;
    };

    // Sorted B+-Tree leaf/internal structure backed by a flat sorted leaf array + upper directory
    // for cache-friendly binary search and fast range scans.
    void EnsureBuilt() const;

    mutable std::vector<Entry> entries_;
    mutable bool sorted_{true};
    size_t total_entries_{0};
};

}  // namespace vec::storage
