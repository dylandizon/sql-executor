#pragma once

#include <cstddef>
#include <memory_resource>
#include <vector>

#include "vec/vector/column_vector.hpp"
#include "vec/vector/selection_vector.hpp"
#include "vec/vector/types.hpp"

namespace vec::vector {

/// A horizontal batch of ColumnVectors (up to kVectorSize rows) sharing a logical row count
/// and an optional SelectionVector for zero-copy filtering.
class DataChunk {
public:
    DataChunk() = default;

    void Initialize(const std::vector<DataType>& types, size_t capacity = kVectorSize,
                    std::pmr::memory_resource* mr = std::pmr::get_default_resource());

    void Reset();

    size_t ColumnCount() const noexcept { return columns_.size(); }
    size_t Capacity() const noexcept { return capacity_; }
    size_t Size() const noexcept { return count_; }
    size_t RawSize() const noexcept { return raw_count_; }
    bool Empty() const noexcept { return count_ == 0; }

    bool HasSelection() const noexcept { return has_sel_; }
    const SelectionVector& Selection() const noexcept { return sel_; }

    void SetCardinality(size_t count) noexcept;

    /// Applies a SelectionVector (indices in [0, Size())) without copying column buffers.
    /// If a selection is already active, composes the two selections.
    void ApplySelection(const SelectionVector& sel, size_t sel_count) noexcept;

    /// Materializes any active selection and non-FLAT encodings into contiguous FLAT columns.
    void Flatten();

    /// Compacts active selected rows into contiguous rows in-place, clearing the selection.
    void Compact();

    /// Compacts only if a selection is active and density (Size() / RawSize()) < threshold.
    /// Returns true if compaction occurred.
    bool CompactIfSparse(double threshold = 0.25);

    /// Copies logical rows [0, Size()) into `dest` as FLAT columns.
    void CopyTo(DataChunk& dest) const;

    ColumnVector& Column(size_t idx) noexcept { return columns_[idx]; }
    const ColumnVector& Column(size_t idx) const noexcept { return columns_[idx]; }

private:
    std::vector<ColumnVector> columns_;
    size_t capacity_{kVectorSize};
    size_t count_{0};
    size_t raw_count_{0};
    bool has_sel_{false};
    SelectionVector sel_;
};

}  // namespace vec::vector
