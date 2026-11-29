#pragma once

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory_resource>

#include "vec/vector/memory.hpp"
#include "vec/vector/types.hpp"

namespace vec::vector {

/// Bitset tracking NULL/valid status per row (1 = valid, 0 = NULL).
/// Uses inline 64-byte-aligned storage for capacities <= kVectorSize,
/// and falls back to AlignedBuffer for larger capacities (e.g., Row Groups).
class ValidityMask {
public:
    static constexpr size_t kBitsPerWord = 64;
    static constexpr size_t kInlineWords = (kVectorSize + kBitsPerWord - 1) / kBitsPerWord;

    explicit ValidityMask(size_t capacity = kVectorSize,
                          std::pmr::memory_resource* mr = std::pmr::get_default_resource())
        : capacity_(capacity) {
        if (capacity_ > kVectorSize) {
            const size_t words = WordCount(capacity_);
            heap_words_.Resize(words * sizeof(uint64_t), mr, kCacheLineAlignment);
            words_ptr_ = heap_words_.As<uint64_t>();
        } else {
            words_ptr_ = inline_words_;
        }
        SetAllValid();
    }

    ValidityMask(const ValidityMask& other) : capacity_(other.capacity_), all_valid_(other.all_valid_) {
        if (capacity_ > kVectorSize) {
            const size_t words = WordCount(capacity_);
            heap_words_.Resize(words * sizeof(uint64_t), other.heap_words_.Resource(),
                               kCacheLineAlignment);
            words_ptr_ = heap_words_.As<uint64_t>();
        } else {
            words_ptr_ = inline_words_;
        }
        if (!all_valid_) {
            std::memcpy(words_ptr_, other.words_ptr_, WordCount(capacity_) * sizeof(uint64_t));
        }
    }

    ValidityMask& operator=(const ValidityMask& other) {
        if (this == &other) {
            return *this;
        }
        capacity_ = other.capacity_;
        all_valid_ = other.all_valid_;
        if (capacity_ > kVectorSize) {
            heap_words_.Resize(WordCount(capacity_) * sizeof(uint64_t),
                               other.heap_words_.Resource(), kCacheLineAlignment);
            words_ptr_ = heap_words_.As<uint64_t>();
        } else {
            heap_words_.Reset();
            words_ptr_ = inline_words_;
        }
        if (!all_valid_) {
            std::memcpy(words_ptr_, other.words_ptr_, WordCount(capacity_) * sizeof(uint64_t));
        }
        return *this;
    }

    ValidityMask(ValidityMask&& other) noexcept
        : heap_words_(std::move(other.heap_words_)),
          capacity_(other.capacity_),
          all_valid_(other.all_valid_) {
        if (capacity_ > kVectorSize) {
            words_ptr_ = heap_words_.As<uint64_t>();
        } else {
            std::memcpy(inline_words_, other.inline_words_, sizeof(inline_words_));
            words_ptr_ = inline_words_;
        }
        other.words_ptr_ = other.inline_words_;
        other.capacity_ = kVectorSize;
        other.all_valid_ = true;
    }

    ValidityMask& operator=(ValidityMask&& other) noexcept {
        if (this != &other) {
            heap_words_ = std::move(other.heap_words_);
            capacity_ = other.capacity_;
            all_valid_ = other.all_valid_;
            if (capacity_ > kVectorSize) {
                words_ptr_ = heap_words_.As<uint64_t>();
            } else {
                std::memcpy(inline_words_, other.inline_words_, sizeof(inline_words_));
                words_ptr_ = inline_words_;
            }
            other.words_ptr_ = other.inline_words_;
            other.capacity_ = kVectorSize;
            other.all_valid_ = true;
        }
        return *this;
    }

    static constexpr size_t WordCount(size_t bits) noexcept {
        return (bits + kBitsPerWord - 1) / kBitsPerWord;
    }

    size_t Capacity() const noexcept { return capacity_; }
    bool IsAllValid() const noexcept { return all_valid_; }

    bool IsValid(size_t row) const noexcept {
        assert(row < capacity_);
        if (all_valid_) {
            return true;
        }
        const uint64_t word = WordPtr()[row / kBitsPerWord];
        return ((word >> (row % kBitsPerWord)) & 1ULL) != 0;
    }

    void SetValid(size_t row, bool valid) noexcept {
        assert(row < capacity_);
        if (valid) {
            if (all_valid_) {
                return;
            }
            MutableWordPtr()[row / kBitsPerWord] |= (1ULL << (row % kBitsPerWord));
        } else {
            MaterializeAllValidIfNeeded();
            MutableWordPtr()[row / kBitsPerWord] &= ~(1ULL << (row % kBitsPerWord));
        }
    }

    void SetInvalid(size_t row) noexcept { SetValid(row, false); }

    void SetAllValid() noexcept { all_valid_ = true; }

    void SetAllInvalid() noexcept {
        all_valid_ = false;
        std::memset(MutableWordPtr(), 0, WordCount(capacity_) * sizeof(uint64_t));
    }

    size_t CountValid(size_t count) const noexcept {
        assert(count <= capacity_);
        if (count == 0) {
            return 0;
        }
        if (all_valid_) {
            return count;
        }
        const uint64_t* words = WordPtr();
        const size_t full_words = count / kBitsPerWord;
        size_t total = 0;
        for (size_t i = 0; i < full_words; ++i) {
            total += static_cast<size_t>(std::popcount(words[i]));
        }
        const size_t rem = count % kBitsPerWord;
        if (rem > 0) {
            const uint64_t mask = (1ULL << rem) - 1ULL;
            total += static_cast<size_t>(std::popcount(words[full_words] & mask));
        }
        return total;
    }

    void AndWith(const ValidityMask& other, size_t count) noexcept {
        assert(count <= capacity_ && count <= other.capacity_);
        if (other.all_valid_) {
            return;
        }
        if (all_valid_) {
            CopyFrom(other, count);
            return;
        }
        uint64_t* dst = MutableWordPtr();
        const uint64_t* src = other.WordPtr();
        const size_t words = WordCount(count);
        for (size_t i = 0; i < words; ++i) {
            dst[i] &= src[i];
        }
    }

    void CopyFrom(const ValidityMask& other, size_t count) noexcept {
        assert(count <= capacity_ && count <= other.capacity_);
        if (other.all_valid_) {
            SetAllValid();
            return;
        }
        MaterializeAllValidIfNeeded();
        const size_t words = WordCount(count);
        std::memcpy(MutableWordPtr(), other.WordPtr(), words * sizeof(uint64_t));
    }

    /// Ensures the bitmask words are materialized (useful before passing to SIMD kernels).
    const uint64_t* Data() noexcept {
        MaterializeAllValidIfNeeded();
        return WordPtr();
    }

    const uint64_t* Data() const noexcept {
        assert(!all_valid_ && "Call non-const Data() or check IsAllValid() first");
        return WordPtr();
    }

    uint64_t* MutableData() noexcept {
        MaterializeAllValidIfNeeded();
        return MutableWordPtr();
    }

private:
    void MaterializeAllValidIfNeeded() noexcept {
        if (all_valid_) {
            std::memset(MutableWordPtr(), 0xFF, WordCount(capacity_) * sizeof(uint64_t));
            all_valid_ = false;
        }
    }

    const uint64_t* WordPtr() const noexcept { return words_ptr_; }

    uint64_t* MutableWordPtr() noexcept { return words_ptr_; }

    alignas(kCacheLineAlignment) uint64_t inline_words_[kInlineWords]{};
    AlignedBuffer heap_words_;
    uint64_t* words_ptr_{inline_words_};
    size_t capacity_{kVectorSize};
    bool all_valid_{true};
};

}  // namespace vec::vector
