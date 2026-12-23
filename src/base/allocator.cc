// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>

#include "config/build_config.h"
#include "fpag/base/numeric.h"

// Sanitizer and wasm builds keep the system allocator.
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) && \
    !defined(__SANITIZE_MEMORY__) && !BUILD_FLAG(IS_OS_ASMJS)

namespace {

// A block carries a sixteen byte header, so a payload handed back can be
// matched to the size class whose free list it belongs on, and the alignment
// arithmetic stays a single subtraction. Blocks above the largest class come
// straight from the system allocator.
constexpr usize ALIGN = 16;
constexpr usize SMALL_LIMIT = 256;
constexpr usize SMALL_STEP = 16;
constexpr usize LARGE_LIMIT = 4096;
constexpr usize LARGE_STEP = 64;
constexpr usize SMALL_CLASSES = SMALL_LIMIT / SMALL_STEP;
constexpr usize CLASSES =
    SMALL_CLASSES + (LARGE_LIMIT - SMALL_LIMIT) / LARGE_STEP;
constexpr usize CHUNK = usize{64} << 10;
constexpr u32 SYSTEM = 0xFFFFFFFFu;

struct alignas(ALIGN) Header {
  u32 class_index;
  u32 _pad = 0;
  // Original allocation pointer. For a system block this is the pointer passed
  // to std::free; for pool blocks it is unused.
  void* raw = nullptr;
};

static_assert(sizeof(Header) == ALIGN);

// Free lists and the bump region are per thread, and a chunk is never returned
// to the system, so a block freed on another thread is recycled here without
// touching the memory of the thread that allocated it.
thread_local void* free_lists[CLASSES];
thread_local char* bump = nullptr;
thread_local char* bump_end = nullptr;

u32 class_of(usize size) {
  if (size <= SMALL_LIMIT) {
    return static_cast<u32>((size - 1) / SMALL_STEP);
  }
  return static_cast<u32>(SMALL_CLASSES +
                          (size - SMALL_LIMIT - 1) / LARGE_STEP);
}

usize block_size(u32 class_index) {
  if (class_index < SMALL_CLASSES) {
    return (usize{class_index} + 1) * SMALL_STEP;
  }
  return SMALL_LIMIT + (usize{class_index} - SMALL_CLASSES + 1) * LARGE_STEP;
}

// A free list answers most requests, so the two paths behind it - a fresh
// block from the bump region and a block the system owns - stay out of the
// allocating function: no register it saves outlives the fast path, and the
// region refill it rarely takes is not competing for the cache lines it reads.
[[gnu::noinline, gnu::cold]] Header* carve(u32 class_index, usize size) {
  if (class_index == SYSTEM) {
    // A block above the largest class is owned by the system allocator and
    // handed back by the matching free below.
    // ast-grep-ignore: no-c-heap
    auto* raw = std::malloc(size + ALIGN);
    if (raw == nullptr) {
      std::abort();
    }
    auto* header = static_cast<Header*>(raw);
    header->class_index = SYSTEM;
    header->raw = raw;
    return header;
  }
  const usize span = block_size(class_index) + ALIGN;
  if (bump == nullptr || static_cast<usize>(bump_end - bump) < span) {
    // ast-grep-ignore: no-c-heap
    bump = static_cast<char*>(std::malloc(CHUNK));
    if (bump == nullptr) {
      std::abort();
    }
    bump_end = bump + CHUNK;
  }
  auto* header = reinterpret_cast<Header*>(bump);
  bump += span;
  header->class_index = class_index;
  header->raw = nullptr;
  return header;
}

void* allocate(usize size) {
  if (size == 0) {
    size = 1;
  }
  if (size > LARGE_LIMIT) {
    return carve(SYSTEM, size) + 1;
  }
  const u32 class_index = class_of(size);
  if (void* block = free_lists[class_index]; block != nullptr) {
    free_lists[class_index] = *static_cast<void**>(block);
    return block;
  }
  return carve(class_index, size) + 1;
}

void* allocate_aligned(usize size, usize alignment) {
  if (alignment <= ALIGN) {
    return allocate(size);
  }
  if (size == 0) {
    size = 1;
  }
  // The payload must satisfy `alignment`, and the ALIGN-sized header sits
  // immediately before it so deallocate can recover the block. Over-aligned
  // blocks come from the system allocator.
  const usize total = size + alignment + ALIGN;
  // ast-grep-ignore: no-c-heap
  void* raw = std::malloc(total);
  if (raw == nullptr) {
    std::abort();
  }
  const auto base = reinterpret_cast<std::uintptr_t>(raw) + ALIGN;
  const auto aligned = (base + alignment - 1) & ~(alignment - 1);
  auto* header = reinterpret_cast<Header*>(aligned) - 1;
  header->class_index = SYSTEM;
  header->raw = raw;
  return header + 1;
}

void deallocate(void* payload) noexcept {
  if (payload == nullptr) {
    return;
  }
  auto* header = static_cast<Header*>(payload) - 1;
  const u32 class_index = header->class_index;
  if (class_index != SYSTEM && class_index >= CLASSES) {
    std::fprintf(stderr, "delete of a block this allocator never carved\n");
    std::abort();
  }
  if (class_index == SYSTEM) {
    // ast-grep-ignore: no-c-heap
    std::free(header->raw);
    return;
  }
  *static_cast<void**>(payload) = free_lists[class_index];
  free_lists[class_index] = payload;
}

usize alignment_of(std::align_val_t alignment) noexcept {
  return static_cast<usize>(alignment);
}

}  // namespace

void* operator new(usize size) {
  return allocate(size);
}

void* operator new[](usize size) {
  return allocate(size);
}

// With exceptions off, libc++'s nothrow forms call std::malloc directly
// instead of the throwing forms, so leaving them to the library pairs a
// malloc'd block with this allocator's delete. Every form this binary can
// pair must route through the same allocate/deallocate.
void* operator new(usize size, const std::nothrow_t&) noexcept {
  return allocate(size);
}

void* operator new[](usize size, const std::nothrow_t&) noexcept {
  return allocate(size);
}

void* operator new(usize size, std::align_val_t alignment) {
  return allocate_aligned(size, alignment_of(alignment));
}

void* operator new[](usize size, std::align_val_t alignment) {
  return allocate_aligned(size, alignment_of(alignment));
}

void* operator new(usize size,
                   std::align_val_t alignment,
                   const std::nothrow_t&) noexcept {
  return allocate_aligned(size, alignment_of(alignment));
}

void* operator new[](usize size,
                     std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
  return allocate_aligned(size, alignment_of(alignment));
}

void operator delete(void* payload) noexcept {
  deallocate(payload);
}

void operator delete[](void* payload) noexcept {
  deallocate(payload);
}

void operator delete(void* payload, usize size) noexcept {
  static_cast<void>(size);
  deallocate(payload);
}

void operator delete[](void* payload, usize size) noexcept {
  static_cast<void>(size);
  deallocate(payload);
}

void operator delete(void* payload, const std::nothrow_t&) noexcept {
  deallocate(payload);
}

void operator delete[](void* payload, const std::nothrow_t&) noexcept {
  deallocate(payload);
}

void operator delete(void* payload, std::align_val_t) noexcept {
  deallocate(payload);
}

void operator delete[](void* payload, std::align_val_t) noexcept {
  deallocate(payload);
}

void operator delete(void* payload, usize, std::align_val_t) noexcept {
  deallocate(payload);
}

void operator delete[](void* payload, usize, std::align_val_t) noexcept {
  deallocate(payload);
}

void operator delete(void* payload,
                     std::align_val_t,
                     const std::nothrow_t&) noexcept {
  deallocate(payload);
}

void operator delete[](void* payload,
                       std::align_val_t,
                       const std::nothrow_t&) noexcept {
  deallocate(payload);
}

#endif
