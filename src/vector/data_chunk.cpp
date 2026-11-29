#include "vec/vector/data_chunk.hpp"

#include <cassert>

namespace vec::vector {

void DataChunk::Initialize(const std::vector<DataType>& types, size_t capacity,
                           std::pmr::memory_resource* mr) {
    capacity_ = capacity;
    count_ = 0;
    raw_count_ = 0;
    has_sel_ = false;
    sel_ = SelectionVector(capacity_, mr);
    columns_.clear();
    columns_.reserve(types.size());
    for (DataType t : types) {
        columns_.emplace_back(t, capacity_, mr);
    }
}

void DataChunk::Reset() {
    count_ = 0;
    raw_count_ = 0;
    has_sel_ = false;
    for (auto& col : columns_) {
        col.Reset();
    }
}

void DataChunk::SetCardinality(size_t count) noexcept {
    assert(count <= capacity_);
    count_ = count;
    raw_count_ = count;
    has_sel_ = false;
}

void DataChunk::ApplySelection(const SelectionVector& sel, size_t sel_count) noexcept {
    assert(sel_count <= count_);
    if (!has_sel_) {
        uint16_t* dst = sel_.MutableData();
        const uint16_t* src = sel.Data();
        for (size_t i = 0; i < sel_count; ++i) {
            assert(src[i] < raw_count_);
            dst[i] = src[i];
        }
        sel_.SetCount(sel_count);
        has_sel_ = true;
        count_ = sel_count;
    } else {
        // Compose: new_sel[i] = sel_[sel[i]]
        // Safe in-place only if we read from old sel_ or use a temporary; since sel_ is small
        // (<= 2KB), write into a local SelectionVector or temp array.
        SelectionVector composed(capacity_);
        uint16_t* dst = composed.MutableData();
        const uint16_t* cur = sel_.Data();
        const uint16_t* next = sel.Data();
        for (size_t i = 0; i < sel_count; ++i) {
            assert(next[i] < count_);
            dst[i] = cur[next[i]];
        }
        composed.SetCount(sel_count);
        sel_ = std::move(composed);
        count_ = sel_count;
    }
}

void DataChunk::Compact() {
    if (!has_sel_) {
        return;
    }
    for (auto& col : columns_) {
        col.Compact(sel_, count_);
    }
    raw_count_ = count_;
    has_sel_ = false;
}

bool DataChunk::CompactIfSparse(double threshold) {
    if (!has_sel_ || raw_count_ == 0) {
        return false;
    }
    const double density = static_cast<double>(count_) / static_cast<double>(raw_count_);
    if (density < threshold) {
        Compact();
        return true;
    }
    return false;
}

void DataChunk::Flatten() {
    if (has_sel_) {
        Compact();
    }
    for (auto& col : columns_) {
        col.Flatten(count_);
    }
}

void DataChunk::CopyTo(DataChunk& dest) const {
    assert(dest.ColumnCount() == ColumnCount());
    assert(count_ <= dest.Capacity());
    const SelectionVector* sel_ptr = has_sel_ ? &sel_ : nullptr;
    for (size_t c = 0; c < columns_.size(); ++c) {
        columns_[c].CopyTo(dest.columns_[c], sel_ptr, count_);
    }
    dest.SetCardinality(count_);
}

}  // namespace vec::vector
