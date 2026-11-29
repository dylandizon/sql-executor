#include "vec/vector/memory.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <new>

namespace vec::vector {

void* AllocateAligned(std::pmr::memory_resource* mr, size_t bytes, size_t alignment) {
    if (bytes == 0) {
        return nullptr;
    }
    if (mr == nullptr) {
        mr = std::pmr::get_default_resource();
    }
    const size_t effective_align = std::max(alignment, alignof(std::max_align_t));
    return mr->allocate(bytes, effective_align);
}

void DeallocateAligned(std::pmr::memory_resource* mr, void* ptr, size_t bytes,
                       size_t alignment) noexcept {
    if (ptr == nullptr || bytes == 0) {
        return;
    }
    if (mr == nullptr) {
        mr = std::pmr::get_default_resource();
    }
    const size_t effective_align = std::max(alignment, alignof(std::max_align_t));
    mr->deallocate(ptr, bytes, effective_align);
}

AlignedBuffer::AlignedBuffer(size_t bytes, std::pmr::memory_resource* mr, size_t alignment)
    : size_bytes_(bytes),
      alignment_(std::max(alignment, alignof(std::max_align_t))),
      mr_(mr ? mr : std::pmr::get_default_resource()) {
    if (size_bytes_ > 0) {
        data_ = static_cast<std::byte*>(AllocateAligned(mr_, size_bytes_, alignment_));
    }
}

AlignedBuffer::~AlignedBuffer() { Reset(); }

AlignedBuffer::AlignedBuffer(AlignedBuffer&& other) noexcept
    : data_(other.data_),
      size_bytes_(other.size_bytes_),
      alignment_(other.alignment_),
      mr_(other.mr_) {
    other.data_ = nullptr;
    other.size_bytes_ = 0;
}

AlignedBuffer& AlignedBuffer::operator=(AlignedBuffer&& other) noexcept {
    if (this != &other) {
        Reset();
        data_ = other.data_;
        size_bytes_ = other.size_bytes_;
        alignment_ = other.alignment_;
        mr_ = other.mr_;
        other.data_ = nullptr;
        other.size_bytes_ = 0;
    }
    return *this;
}

void AlignedBuffer::Resize(size_t bytes, std::pmr::memory_resource* mr, size_t alignment) {
    std::pmr::memory_resource* target_mr = mr ? mr : (mr_ ? mr_ : std::pmr::get_default_resource());
    const size_t target_align = std::max(alignment, alignof(std::max_align_t));
    if (bytes == size_bytes_ && target_mr == mr_ && target_align == alignment_) {
        return;
    }
    Reset();
    mr_ = target_mr;
    alignment_ = target_align;
    size_bytes_ = bytes;
    if (size_bytes_ > 0) {
        data_ = static_cast<std::byte*>(AllocateAligned(mr_, size_bytes_, alignment_));
    }
}

void AlignedBuffer::Reset() noexcept {
    if (data_ != nullptr) {
        DeallocateAligned(mr_, data_, size_bytes_, alignment_);
        data_ = nullptr;
        size_bytes_ = 0;
    }
}

ThreadArena::ThreadArena(size_t initial_bytes, std::pmr::memory_resource* upstream)
    : monotonic_(initial_bytes, upstream ? upstream : std::pmr::get_default_resource()),
      pool_(&monotonic_) {}

void ThreadArena::Reset() {
    pool_.release();
    monotonic_.release();
}

ThreadArena& ThreadArena::Current() {
    thread_local ThreadArena arena;
    return arena;
}

}  // namespace vec::vector
