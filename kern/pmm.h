// Physical memory manager interface
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "hal/hal.h"
#include "spinlock.h"

namespace kern {

// Dynamically-sized, word-size-agnostic physical page frame allocator.
// Places its bitmap and per-page refcount table in discovered usable RAM at boot
// so static kernel BSS stays minimal while scaling to all installed memory.
class Pmm {
public:
#ifdef __sparc__
    static constexpr size_t kPageSize  = 8192;
    static constexpr size_t kPageShift = 13;
#else
    static constexpr size_t kPageSize  = 4096;
    static constexpr size_t kPageShift = 12;
#endif

    void init(const hal::MemRegion* regions, uint32_t count, uintptr_t phys_direct_base = 0);
    hal::PhysAddr alloc_page();
    hal::PhysAddr alloc_contiguous(size_t num_pages);
    hal::PhysAddr alloc_contiguous_below(size_t num_pages, hal::PhysAddr max_pa, size_t boundary = 0);
    void free_contiguous(hal::PhysAddr pa, size_t num_pages);
    bool retain_page(hal::PhysAddr pa);
    uint16_t ref_count(hal::PhysAddr pa) const;
    void free_page(hal::PhysAddr pa);

    uint64_t total_usable_bytes() const { return total_usable_bytes_; }
    size_t free_pages() const { return free_pages_; }
    size_t managed_pages() const { return managed_pages_; }

private:
    void lock() const;
    void unlock() const;
    bool is_free(size_t idx) const;
    void set_free(size_t idx);
    void set_used(size_t idx);

    hal::PhysAddr base_addr_ = 0;
    size_t managed_pages_ = 0;
    size_t free_pages_ = 0;
    size_t next_hint_ = 0;
    uint64_t total_usable_bytes_ = 0;
    uint32_t* bitmap_ = nullptr;
    uint16_t* refcnt_ = nullptr;
    mutable SpinLock lock_{};
};

} // namespace kern
