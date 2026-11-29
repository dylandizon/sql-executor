#pragma once

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <utility>

#include "vec/vector/types.hpp"

namespace vec::vector {

/// Allocates `bytes` with `alignment` from `mr`, returning nullptr if `bytes == 0`.
void* AllocateAligned(std::pmr::memory_resource* mr, size_t bytes,
                      size_t alignment = kCacheLineAlignment);

/// Deallocates memory obtained from `AllocateAligned` with the same `bytes` and `alignment`.
void DeallocateAligned(std::pmr::memory_resource* mr, void* ptr, size_t bytes,
                       size_t alignment = kCacheLineAlignment) noexcept;

/// RAII 64-byte-aligned buffer backed by a `std::pmr::memory_resource`.
class AlignedBuffer {
public:
    AlignedBuffer() noexcept = default;
    AlignedBuffer(size_t bytes, std::pmr::memory_resource* mr = std::pmr::get_default_resource(),
                  size_t alignment = kCacheLineAlignment);
    ~AlignedBuffer();

    AlignedBuffer(const AlignedBuffer&) = delete;
    AlignedBuffer& operator=(const AlignedBuffer&) = delete;

    AlignedBuffer(AlignedBuffer&& other) noexcept;
    AlignedBuffer& operator=(AlignedBuffer&& other) noexcept;

    void Resize(size_t bytes, std::pmr::memory_resource* mr = nullptr,
                size_t alignment = kCacheLineAlignment);
    void Reset() noexcept;

    std::byte* Data() noexcept { return data_; }
    const std::byte* Data() const noexcept { return data_; }
    size_t SizeBytes() const noexcept { return size_bytes_; }
    size_t Alignment() const noexcept { return alignment_; }
    std::pmr::memory_resource* Resource() const noexcept { return mr_; }
    bool Empty() const noexcept { return data_ == nullptr || size_bytes_ == 0; }

    template <typename T>
    T* As() noexcept {
        return reinterpret_cast<T*>(data_);
    }

    template <typename T>
    const T* As() const noexcept {
        return reinterpret_cast<const T*>(data_);
    }

private:
    std::byte* data_{nullptr};
    size_t size_bytes_{0};
    size_t alignment_{kCacheLineAlignment};
    std::pmr::memory_resource* mr_{nullptr};
};

/// Per-thread scratch arena combining a stack-backed or heap-backed monotonic buffer
/// with an unsynchronized pool resource for variable-size allocations.
class ThreadArena {
public:
    static constexpr size_t kDefaultInitialBytes = 256 * 1024;  // 256 KiB

    explicit ThreadArena(size_t initial_bytes = kDefaultInitialBytes,
                         std::pmr::memory_resource* upstream = std::pmr::get_default_resource());

    ThreadArena(const ThreadArena&) = delete;
    ThreadArena& operator=(const ThreadArena&) = delete;

    std::pmr::memory_resource* Monotonic() noexcept { return &monotonic_; }
    std::pmr::memory_resource* Pool() noexcept { return &pool_; }

    /// Releases all allocations from both the pool and the monotonic buffer.
    void Reset();

    /// Returns a thread-local scratch arena for the calling thread.
    static ThreadArena& Current();

private:
    std::pmr::monotonic_buffer_resource monotonic_;
    std::pmr::unsynchronized_pool_resource pool_;
};

}  // namespace vec::vector
