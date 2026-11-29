#include "vec/storage/btree.hpp"

#include <algorithm>
#include <stdexcept>

namespace vec::storage {

void BPlusTree::Clear() {
    entries_.clear();
    sorted_ = true;
    total_entries_ = 0;
}

void BPlusTree::Insert(int64_t key, RowId row_id) {
    entries_.push_back(Entry{key, row_id});
    sorted_ = false;
    ++total_entries_;
}

void BPlusTree::BuildFromTable(const Table& table, size_t col_idx) {
    Clear();
    entries_.reserve(table.RowCount());
    const auto phys_type = table.Schema().columns.at(col_idx).PhysicalType();
    if (phys_type != vector::DataType::kInt64 && phys_type != vector::DataType::kBool) {
        throw std::runtime_error("BPlusTree index currently supports INT64/DATE/BOOL columns");
    }

    for (size_t g = 0; g < table.RowGroupCount(); ++g) {
        const auto& rg = table.GetRowGroup(g);
        const auto& col = rg.Column(col_idx);
        const bool all_valid = col.validity.IsAllValid();
        const size_t rc = rg.RowCount();

        if (phys_type == vector::DataType::kInt64) {
            const auto* data = col.buffer.As<int64_t>();
            for (size_t r = 0; r < rc; ++r) {
                if (all_valid || col.validity.IsValid(r)) {
                    entries_.push_back(
                        Entry{data[r], RowId{static_cast<uint32_t>(g), static_cast<uint32_t>(r)}});
                }
            }
        } else {
            const auto* data = col.buffer.As<uint8_t>();
            for (size_t r = 0; r < rc; ++r) {
                if (all_valid || col.validity.IsValid(r)) {
                    entries_.push_back(Entry{data[r] ? 1 : 0,
                                             RowId{static_cast<uint32_t>(g), static_cast<uint32_t>(r)}});
                }
            }
        }
    }
    total_entries_ = entries_.size();
    sorted_ = false;
    EnsureBuilt();
}

void BPlusTree::EnsureBuilt() const {
    if (!sorted_) {
        std::sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) {
            if (a.key != b.key) return a.key < b.key;
            return a.row_id < b.row_id;
        });
        sorted_ = true;
    }
}

void BPlusTree::PointLookup(int64_t key, std::vector<RowId>& out) const {
    RangeLookup(key, true, key, true, out);
}

void BPlusTree::RangeLookup(int64_t lo, bool lo_inclusive, int64_t hi, bool hi_inclusive,
                            std::vector<RowId>& out) const {
    EnsureBuilt();
    auto it_beg = lo_inclusive
                      ? std::lower_bound(entries_.begin(), entries_.end(), lo,
                                         [](const Entry& e, int64_t k) { return e.key < k; })
                      : std::upper_bound(entries_.begin(), entries_.end(), lo,
                                         [](int64_t k, const Entry& e) { return k < e.key; });

    auto it_end = hi_inclusive
                      ? std::upper_bound(entries_.begin(), entries_.end(), hi,
                                         [](int64_t k, const Entry& e) { return k < e.key; })
                      : std::lower_bound(entries_.begin(), entries_.end(), hi,
                                         [](const Entry& e, int64_t k) { return e.key < k; });

    for (auto it = it_beg; it < it_end; ++it) {
        out.push_back(it->row_id);
    }
}

}  // namespace vec::storage
