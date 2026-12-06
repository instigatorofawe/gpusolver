#include "gpusolver/arena.hpp"

#include <sys/mman.h>

#include <cstdint>
#include <cstring>
#include <new>

namespace gs {

namespace {

void* map(size_t bytes) {
  void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  return p == MAP_FAILED ? nullptr : p;
}

// kArenaPageSize-aligned anonymous memory. Apple Silicon's VM page is 16 KiB, so mmap is aligned already;
// on 4 KiB-page systems (Linux x86-64, most Linux arm64) map one extra arena page and unmap the slack on
// both sides, so that deallocate can unmap exactly [p, p + bytes).
void* mmap_allocate(size_t bytes, void*) {
  void* p = map(bytes);
  if (!p || reinterpret_cast<uintptr_t>(p) % kArenaPageSize == 0) return p;
  munmap(p, bytes);
  const size_t padded = bytes + kArenaPageSize;
  auto* raw = static_cast<std::byte*>(map(padded));
  if (!raw) return nullptr;
  const uintptr_t r = reinterpret_cast<uintptr_t>(raw);
  const size_t head = size_t((kArenaPageSize - r % kArenaPageSize) % kArenaPageSize);
  const size_t tail = padded - head - bytes;
  if (head) munmap(raw, head);
  if (tail) munmap(raw + head + bytes, tail);
  return raw + head;
}

void mmap_deallocate(void* p, size_t bytes, void*) { munmap(p, bytes); }

}  // namespace

ArenaAllocator default_arena_allocator() { return {mmap_allocate, mmap_deallocate, nullptr}; }

Arena::Arena(size_t bytes, ArenaAllocator alloc) : alloc_(alloc) {
  size_ = round_up(bytes == 0 ? 1 : bytes, kArenaPageSize);
  void* p = alloc_.allocate ? alloc_.allocate(size_, alloc_.user) : nullptr;
  if (!p || (reinterpret_cast<uintptr_t>(p) % kArenaPageSize) != 0) {
    if (p && alloc_.deallocate) alloc_.deallocate(p, size_, alloc_.user);
    size_ = 0;
    throw std::bad_alloc();
  }
  data_ = static_cast<std::byte*>(p);
}

Arena& Arena::operator=(Arena&& o) noexcept {
  if (this != &o) {
    release();
    data_ = o.data_;
    size_ = o.size_;
    alloc_ = o.alloc_;
    o.data_ = nullptr;
    o.size_ = 0;
  }
  return *this;
}

void Arena::release() {
  if (data_ && alloc_.deallocate) alloc_.deallocate(data_, size_, alloc_.user);
  data_ = nullptr;
  size_ = 0;
}

void Arena::zero(size_t offset, size_t bytes) { std::memset(data_ + offset, 0, bytes); }

}  // namespace gs
