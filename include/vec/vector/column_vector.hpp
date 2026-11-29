#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>

#include "vec/vector/memory.hpp"
#include "vec/vector/selection_vector.hpp"
#include "vec/vector/types.hpp"
#include "vec/vector/validity_mask.hpp"

namespace vec::vector {

/// Contiguous 64-byte-aligned typed column vector supporting FLAT, CONSTANT, and DICTIONARY
/// encodings, plus a ValidityMask for NULLs.
class ColumnVector {
public:
    explicit ColumnVector(DataType type, size_t capacity = kVectorSize,
                          std::pmr::memory_resource* mr = std::pmr::get_default_resource());

    ColumnVector(const ColumnVector&) = delete;
    ColumnVector& operator=(const ColumnVector&) = delete;
    ColumnVector(ColumnVector&&) noexcept = default;
    ColumnVector& operator=(ColumnVector&&) noexcept = default;

    static ColumnVector MakeConstant(
        DataType type, const ScalarValue& value, size_t capacity = kVectorSize,
        std::pmr::memory_resource* mr = std::pmr::get_default_resource());

    DataType Type() const noexcept { return type_; }
    VectorEncoding Encoding() const noexcept { return encoding_; }
    size_t Capacity() const noexcept { return capacity_; }
    std::pmr::memory_resource* Resource() const noexcept { return mr_; }

    ValidityMask& Validity() noexcept { return validity_; }
    const ValidityMask& Validity() const noexcept { return validity_; }

    /// Returns true if row `row` is non-NULL under the current encoding.
    bool IsValid(size_t row) const noexcept;

    /// Resets to FLAT encoding with all rows marked valid (reusing existing buffer if owned).
    void Reset();

    /// Sets this vector to CONSTANT encoding holding `value` (or NULL if std::monostate).
    void SetConstant(const ScalarValue& value);

    /// Zero-copy alias to `other`'s buffer and validity (non-owning for FLAT).
    void Reference(const ColumnVector& other);

    /// Creates a DICTIONARY-encoded view over a shared copy/snapshot of `source` via `sel`.
    /// If `source` is CONSTANT, stays CONSTANT. If `source` is DICTIONARY, composes selection.
    void Slice(const std::shared_ptr<const ColumnVector>& source, const SelectionVector& sel,
               size_t sel_count);

    /// Materializes CONSTANT or DICTIONARY encoding into a contiguous 64-byte-aligned FLAT buffer.
    void Flatten(size_t count);

    /// Compacts `count` selected rows in-place into FLAT encoding.
    void Compact(const SelectionVector& sel, size_t sel_count);

    /// Copies `count` rows (optionally indexed by `sel`) into `dest` as FLAT.
    void CopyTo(ColumnVector& dest, const SelectionVector* sel, size_t count) const;

    ScalarValue GetValue(size_t row) const;
    void SetValue(size_t row, const ScalarValue& value);

    const std::byte* RawData() const noexcept {
        return external_data_ ? external_data_ : buffer_.Data();
    }

    std::byte* MutableRawData() noexcept {
        assert(external_data_ == nullptr && "Cannot mutate non-owning referenced ColumnVector");
        return buffer_.Data();
    }

    template <typename T>
    const T* Data() const noexcept {
        assert(encoding_ == VectorEncoding::kFlat || encoding_ == VectorEncoding::kConstant);
        assert(sizeof(T) == DataTypeSize(type_));
        return reinterpret_cast<const T*>(RawData());
    }

    template <typename T>
    T* MutableData() noexcept {
        assert(encoding_ == VectorEncoding::kFlat || encoding_ == VectorEncoding::kConstant);
        assert(sizeof(T) == DataTypeSize(type_));
        return reinterpret_cast<T*>(MutableRawData());
    }

    const SelectionVector& DictSelection() const noexcept { return dict_sel_; }
    const std::shared_ptr<const ColumnVector>& Dictionary() const noexcept { return dict_child_; }

private:
    void EnsureOwnedBuffer(size_t min_elements);
    ScalarValue ReadFlatElement(size_t physical_idx) const;
    void WriteFlatElement(size_t physical_idx, const ScalarValue& value);

    DataType type_;
    VectorEncoding encoding_{VectorEncoding::kFlat};
    size_t capacity_{kVectorSize};
    std::pmr::memory_resource* mr_{std::pmr::get_default_resource()};

    AlignedBuffer buffer_;
    const std::byte* external_data_{nullptr};
    ValidityMask validity_;

    // Dictionary encoding state
    std::shared_ptr<const ColumnVector> dict_child_;
    SelectionVector dict_sel_;
};

}  // namespace vec::vector
