#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory_resource>

#include "vec/vector/memory.hpp"
#include "vec/vector/types.hpp"

namespace vec::vector {

/// Compact array of uint16_t active row indices (<= kVectorSize) for zero-copy filtering.
class SelectionVector {
public:
    explicit SelectionVector(size_t capacity = kVectorSize,
                             std::pmr::memory_resource* mr = std::pmr::get_default_resource())
        : capacity_(capacity) {
        if (capacity_ > kVectorSize) {
            heap_indices_.Resize(capacity_ * sizeof(uint16_t), mr, kCacheLineAlignment);
            data_ptr_ = heap_indices_.As<uint16_t>();
        } else {
            data_ptr_ = inline_indices_;
        }
    }

    SelectionVector(const SelectionVector& other)
        : capacity_(other.capacity_), count_(other.count_) {
        if (capacity_ > kVectorSize) {
            heap_indices_.Resize(capacity_ * sizeof(uint16_t), other.heap_indices_.Resource(),
                                 kCacheLineAlignment);
            data_ptr_ = heap_indices_.As<uint16_t>();
        } else {
            data_ptr_ = inline_indices_;
        }
        if (count_ > 0) {
            std::memcpy(data_ptr_, other.data_ptr_, count_ * sizeof(uint16_t));
        }
    }

    SelectionVector& operator=(const SelectionVector& other) {
        if (this == &other) {
            return *this;
        }
        capacity_ = other.capacity_;
        count_ = other.count_;
        if (capacity_ > kVectorSize) {
            heap_indices_.Resize(capacity_ * sizeof(uint16_t), other.heap_indices_.Resource(),
                                 kCacheLineAlignment);
            data_ptr_ = heap_indices_.As<uint16_t>();
        } else {
            heap_indices_.Reset();
            data_ptr_ = inline_indices_;
        }
        if (count_ > 0) {
            std::memcpy(data_ptr_, other.data_ptr_, count_ * sizeof(uint16_t));
        }
        return *this;
    }

    SelectionVector(SelectionVector&& other) noexcept
        : heap_indices_(std::move(other.heap_indices_)),
          capacity_(other.capacity_),
          count_(other.count_) {
        if (capacity_ > kVectorSize) {
            data_ptr_ = heap_indices_.As<uint16_t>();
        } else {
            if (count_ > 0) {
                std::memcpy(inline_indices_, other.inline_indices_, count_ * sizeof(uint16_t));
            }
            data_ptr_ = inline_indices_;
        }
        other.data_ptr_ = other.inline_indices_;
        other.capacity_ = kVectorSize;
        other.count_ = 0;
    }

    SelectionVector& operator=(SelectionVector&& other) noexcept {
        if (this != &other) {
            heap_indices_ = std::move(other.heap_indices_);
            capacity_ = other.capacity_;
            count_ = other.count_;
            if (capacity_ > kVectorSize) {
                data_ptr_ = heap_indices_.As<uint16_t>();
            } else {
                if (count_ > 0) {
                    std::memcpy(inline_indices_, other.inline_indices_, count_ * sizeof(uint16_t));
                }
                data_ptr_ = inline_indices_;
            }
            other.data_ptr_ = other.inline_indices_;
            other.capacity_ = kVectorSize;
            other.count_ = 0;
        }
        return *this;
    }

    size_t Capacity() const noexcept { return capacity_; }
    size_t Count() const noexcept { return count_; }
    bool Empty() const noexcept { return count_ == 0; }

    void SetCount(size_t count) noexcept {
        assert(count <= capacity_);
        count_ = count;
    }

    uint16_t operator[](size_t i) const noexcept {
        assert(i < count_);
        return Data()[i];
    }

    void SetIndex(size_t i, uint16_t row_idx) noexcept {
        assert(i < capacity_);
        MutableData()[i] = row_idx;
    }

    void ResetIdentity(size_t count) noexcept {
        assert(count <= capacity_);
        uint16_t* ptr = MutableData();
        for (size_t i = 0; i < count; ++i) {
            ptr[i] = static_cast<uint16_t>(i);
        }
        count_ = count;
    }

    double Density(size_t base_count) const noexcept {
        if (base_count == 0) {
            return 0.0;
        }
        return static_cast<double>(count_) / static_cast<double>(base_count);
    }

    const uint16_t* Data() const noexcept { return data_ptr_; }

    uint16_t* MutableData() noexcept { return data_ptr_; }

private:
    alignas(kCacheLineAlignment) uint16_t inline_indices_[kVectorSize]{};
    AlignedBuffer heap_indices_;
    uint16_t* data_ptr_{inline_indices_};
    size_t capacity_{kVectorSize};
    size_t count_{0};
};

}  // namespace vec::vector
