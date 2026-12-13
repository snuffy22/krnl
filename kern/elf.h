// ELF loader interface and loaded-image descriptor
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "hal/hal.h"
#include "pmm.h"

namespace kern {

#if __SIZEOF_POINTER__ == 8 || defined(__i386__)
constexpr size_t kMaxElfPages = 320;
#elif defined(__powerpc__)
// mac99 loads the full gpu-srv image, including BSS, into its 256 task pages.
constexpr size_t kMaxElfPages = 192;
#else
constexpr size_t kMaxElfPages = 112;
#endif

struct ElfLoadResult {
    bool ok;
    bool is_pie;
    hal::VirtAddr load_bias;
    hal::VirtAddr entry;
    hal::VirtAddr max_vaddr;
    hal::VirtAddr bss_start;
    hal::VirtAddr bss_end;
    hal::PhysAddr pages[kMaxElfPages];
    hal::VirtAddr vas[kMaxElfPages];
    uint8_t flags[kMaxElfPages];
    size_t page_count;
};

// Minimal word-size-agnostic ELF32/ELF64 static & PIE (ET_DYN) loader.
// Allocates physical pages from pmm, maps them into `aspace`, copies PT_LOAD segments,
// and applies PT_DYNAMIC relative relocations when loading ET_DYN at `pie_bias`.
ElfLoadResult load_elf(const hal::HalOps& ops,
                       Pmm& pmm,
                       hal::AspaceId aspace,
                       const uint8_t* elf_data,
                       size_t elf_size,
                       hal::VirtAddr pie_bias = 0);

} // namespace kern
