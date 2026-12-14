// Dynamically-sized bitmap physical page-frame allocator with contiguous DMA allocation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "pmm.h"

namespace kern {

void Pmm::lock() const {
    lock_.lock();
}

void Pmm::unlock() const {
    lock_.unlock();
}

bool Pmm::is_free(size_t idx) const {
    return bitmap_ != nullptr && (bitmap_[idx / 32] & (1u << (idx % 32))) != 0;
}

void Pmm::set_free(size_t idx) {
    bitmap_[idx / 32] |= (1u << (idx % 32));
}

void Pmm::set_used(size_t idx) {
    bitmap_[idx / 32] &= ~(1u << (idx % 32));
}

void Pmm::init(const hal::MemRegion* regions, uint32_t count, uintptr_t phys_direct_base) {
    base_addr_ = 0;
    managed_pages_ = 0;
    free_pages_ = 0;
    next_hint_ = 0;
    total_usable_bytes_ = 0;
    bitmap_ = nullptr;
    refcnt_ = nullptr;
    lock_.reset();

    // Pass 1: discover usable physical address span.
    bool found = false;
    hal::PhysAddr max_end = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (regions[i].kind != hal::kMemUsable || regions[i].size < kPageSize) continue;
        total_usable_bytes_ += regions[i].size;
        const hal::PhysAddr start = (regions[i].base + kPageSize - 1) & ~static_cast<hal::PhysAddr>(kPageSize - 1);
        const hal::PhysAddr end   = (regions[i].base + regions[i].size) & ~static_cast<hal::PhysAddr>(kPageSize - 1);
        if (end <= start) continue;
        if (!found || start < base_addr_) {
            base_addr_ = start;
            found = true;
        }
        if (end > max_end) max_end = end;
    }
    if (!found || max_end <= base_addr_) return;

    const uint64_t span_pages64 = (max_end - base_addr_) >> kPageShift;
    const size_t cap_pages = static_cast<size_t>(span_pages64);
    const size_t bitmap_words = (cap_pages + 31) / 32;
    const size_t bitmap_bytes = bitmap_words * sizeof(uint32_t);
    const size_t refcnt_bytes = cap_pages * sizeof(uint16_t);
    const size_t meta_bytes = (bitmap_bytes + refcnt_bytes + kPageSize - 1) & ~(kPageSize - 1);

    // Pass 2: carve metadata storage from the first usable region that fits.
    hal::PhysAddr meta_pa = 0;
    bool have_meta = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (regions[i].kind != hal::kMemUsable || regions[i].size < meta_bytes) continue;
        const hal::PhysAddr start = (regions[i].base + kPageSize - 1) & ~static_cast<hal::PhysAddr>(kPageSize - 1);
        const hal::PhysAddr end   = (regions[i].base + regions[i].size) & ~static_cast<hal::PhysAddr>(kPageSize - 1);
        if (end > start && (end - start) >= meta_bytes) {
            meta_pa = start;
            have_meta = true;
            break;
        }
    }
    if (!have_meta) return;

    const uintptr_t meta_va = phys_direct_base + static_cast<uintptr_t>(meta_pa);
    bitmap_ = reinterpret_cast<uint32_t*>(meta_va);
    refcnt_ = reinterpret_cast<uint16_t*>(meta_va + bitmap_bytes);
    for (size_t i = 0; i < bitmap_words; ++i) bitmap_[i] = 0;
    for (size_t i = 0; i < cap_pages; ++i) refcnt_[i] = 0;

    // Pass 3: populate free bitmap, excluding the metadata pages themselves.
    const hal::PhysAddr meta_end = meta_pa + meta_bytes;
    for (uint32_t i = 0; i < count; ++i) {
        if (regions[i].kind != hal::kMemUsable || regions[i].size < kPageSize) continue;
        const hal::PhysAddr start = (regions[i].base + kPageSize - 1) & ~static_cast<hal::PhysAddr>(kPageSize - 1);
        const hal::PhysAddr end   = (regions[i].base + regions[i].size) & ~static_cast<hal::PhysAddr>(kPageSize - 1);
        if (end <= start || start < base_addr_) continue;
        for (hal::PhysAddr p = start; p < end; p += kPageSize) {
            if (p >= meta_pa && p < meta_end) continue;
            const uint64_t idx64 = (p - base_addr_) >> kPageShift;
            if (idx64 >= cap_pages) break;
            const size_t idx = static_cast<size_t>(idx64);
            if (!is_free(idx)) {
                set_free(idx);
                ++free_pages_;
                if (idx + 1 > managed_pages_) managed_pages_ = idx + 1;
            }
        }
    }
}

hal::PhysAddr Pmm::alloc_page() {
    lock();
    if (!bitmap_) { unlock(); return 0; }
    const size_t nwords = (managed_pages_ + 31) / 32;
    if (nwords == 0) { unlock(); return 0; }
    size_t start = (next_hint_ < nwords) ? next_hint_ : 0;
    for (size_t pass = 0; pass < nwords; ++pass) {
        const size_t w = (start + pass < nwords) ? (start + pass) : (start + pass - nwords);
        const uint32_t bits = bitmap_[w];
        if (bits != 0) {
            const size_t b = static_cast<size_t>(__builtin_ctz(bits));
            const size_t idx = w * 32 + b;
            if (idx < managed_pages_) {
                set_used(idx);
                refcnt_[idx] = 1;
                --free_pages_;
                next_hint_ = w;
                const hal::PhysAddr pa = base_addr_ + static_cast<hal::PhysAddr>(idx) * kPageSize;
                unlock();
                return pa;
            }
        }
    }
    unlock();
    return 0;
}

hal::PhysAddr Pmm::alloc_contiguous(size_t num_pages) {
    if (num_pages == 0) return 0;
    if (num_pages == 1) return alloc_page();
    lock();
    if (!bitmap_ || num_pages > managed_pages_) { unlock(); return 0; }
    size_t run = 0, start = 0;
    for (size_t idx = 0; idx < managed_pages_; ) {
        if (bitmap_[idx / 32] == 0u) {
            idx = (idx & ~size_t(31u)) + 32u;
            run = 0;
            continue;
        }
        if (is_free(idx)) {
            if (run == 0) start = idx;
            ++run;
            if (run == num_pages) {
                for (size_t k = 0; k < num_pages; ++k) {
                    set_used(start + k);
                    refcnt_[start + k] = 1;
                }
                free_pages_ -= num_pages;
                const hal::PhysAddr pa = base_addr_ + static_cast<hal::PhysAddr>(start) * kPageSize;
                unlock();
                return pa;
            }
        } else {
            run = 0;
        }
        ++idx;
    }
    unlock();
    return 0;
}

hal::PhysAddr Pmm::alloc_contiguous_below(size_t num_pages, hal::PhysAddr max_pa, size_t boundary) {
    if (num_pages == 0) return 0;
    lock();
    if (!bitmap_ || num_pages > managed_pages_) { unlock(); return 0; }
    const size_t total_bytes = num_pages * kPageSize;
    size_t run = 0, start = 0;
    for (size_t idx = 0; idx < managed_pages_; ) {
        const hal::PhysAddr pa = base_addr_ + static_cast<hal::PhysAddr>(idx) * kPageSize;
        if (pa + kPageSize > max_pa) break;
        if (bitmap_[idx / 32] == 0u) {
            idx = (idx & ~size_t(31u)) + 32u;
            run = 0;
            continue;
        }
        if (is_free(idx)) {
            if (run == 0) start = idx;
            ++run;
            if (run == num_pages) {
                const hal::PhysAddr s_pa = base_addr_ + static_cast<hal::PhysAddr>(start) * kPageSize;
                const hal::PhysAddr bmask = static_cast<hal::PhysAddr>(boundary - 1u);
                const bool crosses = (boundary > 0u) && ((boundary & (boundary - 1u)) == 0u) &&
                    ((s_pa & ~bmask) != ((s_pa + total_bytes - 1u) & ~bmask));
                if (crosses) {
                    // Slide window forward by 1 page to avoid crossing the ISA DMA boundary.
                    ++start;
                    --run;
                    ++idx;
                    continue;
                }
                for (size_t k = 0; k < num_pages; ++k) {
                    set_used(start + k);
                    refcnt_[start + k] = 1;
                }
                free_pages_ -= num_pages;
                unlock();
                return s_pa;
            }
        } else {
            run = 0;
        }
        ++idx;
    }
    unlock();
    return 0;
}

void Pmm::free_contiguous(hal::PhysAddr pa, size_t num_pages) {
    for (size_t i = 0; i < num_pages; ++i) {
        free_page(pa + static_cast<hal::PhysAddr>(i) * kPageSize);
    }
}

bool Pmm::retain_page(hal::PhysAddr pa) {
    lock();
    if (!bitmap_ || pa < base_addr_ || (pa & (kPageSize - 1)) != 0) { unlock(); return false; }
    uint64_t idx64 = (pa - base_addr_) >> kPageShift;
    if (idx64 >= managed_pages_) { unlock(); return false; }
    size_t idx = static_cast<size_t>(idx64);
    if (is_free(idx) || refcnt_[idx] >= 65535u) {
        unlock();
        return false;
    }
    ++refcnt_[idx];
    unlock();
    return true;
}

uint16_t Pmm::ref_count(hal::PhysAddr pa) const {
    lock();
    if (!bitmap_ || pa < base_addr_ || (pa & (kPageSize - 1)) != 0) { unlock(); return 0; }
    uint64_t idx64 = (pa - base_addr_) >> kPageShift;
    if (idx64 >= managed_pages_) { unlock(); return 0; }
    size_t idx = static_cast<size_t>(idx64);
    const uint16_t rc = is_free(idx) ? 0 : refcnt_[idx];
    unlock();
    return rc;
}

void Pmm::free_page(hal::PhysAddr pa) {
    lock();
    if (!bitmap_ || pa < base_addr_ || (pa & (kPageSize - 1)) != 0) {
        unlock();
        return;
    }
    uint64_t idx64 = (pa - base_addr_) >> kPageShift;
    if (idx64 >= managed_pages_) {
        unlock();
        return;
    }
    size_t idx = static_cast<size_t>(idx64);
    if (!is_free(idx)) {
        if (refcnt_[idx] > 1) {
            --refcnt_[idx];
            unlock();
            return;
        }
        refcnt_[idx] = 0;
        set_free(idx);
        ++free_pages_;
    }
    unlock();
}

} // namespace kern
