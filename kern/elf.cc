// Freestanding ELF32/ELF64 static and PIE executable loader
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "elf.h"

namespace kern {

namespace {

constexpr uint16_t kEtExec = 2;
constexpr uint16_t kEtDyn  = 3;

constexpr uint16_t kEm386     = 3;
constexpr uint16_t kEmMips    = 8;
constexpr uint16_t kEmPpc     = 20;
constexpr uint16_t kEmX86_64  = 62;
constexpr uint16_t kEmAarch64 = 183;
constexpr uint16_t kEmRiscv   = 243;

constexpr uint32_t kPtLoad    = 1;
constexpr uint32_t kPtDynamic = 2;
constexpr uint32_t kPfX = 1u << 0;
constexpr uint32_t kPfW = 1u << 1;
constexpr uint32_t kPfR = 1u << 2;

constexpr uint64_t kDtNull           = 0;
constexpr uint64_t kDtPltgot         = 3;
constexpr uint64_t kDtRela           = 7;
constexpr uint64_t kDtRelasz         = 8;
constexpr uint64_t kDtRelaent        = 9;
constexpr uint64_t kDtRel            = 17;
constexpr uint64_t kDtRelsz          = 18;
constexpr uint64_t kDtRelent         = 19;
constexpr uint64_t kDtMipsLocalGotno = 0x7000000aULL;

struct Elf32Ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
};

struct Elf32Phdr {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
};

struct Elf32Dyn {
    int32_t  d_tag;
    uint32_t d_val;
};

struct Elf32Rel {
    uint32_t r_offset;
    uint32_t r_info;
};

struct Elf32Rela {
    uint32_t r_offset;
    uint32_t r_info;
    int32_t  r_addend;
};

struct Elf64Ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
};

struct Elf64Phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

struct Elf64Dyn {
    int64_t  d_tag;
    uint64_t d_val;
};

struct Elf64Rel {
    uint64_t r_offset;
    uint64_t r_info;
};

struct Elf64Rela {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
};

bool is_relative_reloc(uint16_t machine, uint64_t r_info, bool is64) {
    const uint32_t r_type = is64 ? static_cast<uint32_t>(r_info & 0xFFFFFFFFULL)
                                 : static_cast<uint32_t>(r_info & 0xFFu);
    switch (machine) {
        case kEmRiscv:   return r_type == 3u;
        case kEmAarch64: return r_type == 1027u;
        case kEmX86_64:  return r_type == 8u;
        case kEm386:     return r_type == 8u;
        case kEmPpc:     return r_type == 22u;
        case kEmMips:    return (r_info & 0xFFu) == 3u; // R_MIPS_REL32
        default:         return false;
    }
}

hal::PhysAddr find_loaded_pa(const ElfLoadResult& res, hal::VirtAddr va, size_t* out_idx = nullptr) {
    if (res.page_count == 0) return 0;
    const hal::VirtAddr page_va = va & ~static_cast<hal::VirtAddr>(Pmm::kPageSize - 1);
    const size_t last = res.page_count - 1;
    if (res.vas[last] == page_va) {
        if (out_idx) *out_idx = last;
        return res.pages[last] + (va - page_va);
    }
    for (size_t i = last; i > 0; --i) {
        const size_t idx = i - 1;
        if (res.vas[idx] == page_va) {
            if (out_idx) *out_idx = idx;
            return res.pages[idx] + (va - page_va);
        }
    }
    return 0;
}

bool checked_range(uint64_t off, uint64_t len, uint64_t total) {
    return off <= total && len <= total - off;
}

bool write_loaded_bytes(const hal::HalOps& ops, const ElfLoadResult& res, hal::VirtAddr va,
                        const void* src, size_t len) {
    if (len == 0) return true;
    if (va + static_cast<hal::VirtAddr>(len - 1) < va) return false;
    const auto* bytes = static_cast<const uint8_t*>(src);
    size_t done = 0;
    while (done < len) {
        const hal::VirtAddr cur = va + done;
        const hal::PhysAddr pa = find_loaded_pa(res, cur);
        if (pa == 0) return false;
        size_t chunk = Pmm::kPageSize - static_cast<size_t>(cur & (Pmm::kPageSize - 1));
        if (chunk > len - done) chunk = len - done;
        ops.phys_write(pa, bytes + done, chunk);
        done += chunk;
    }
    return true;
}

void cleanup_loaded_pages(const hal::HalOps& ops, Pmm& pmm, hal::AspaceId aspace, ElfLoadResult& res) {
    for (size_t i = 0; i < res.page_count; ++i) {
        if (res.pages[i] != 0) {
            ops.aspace_map_page(aspace, res.vas[i], 0, 0);
            pmm.free_page(res.pages[i]);
            res.pages[i] = 0;
        }
    }
    res.page_count = 0;
}

bool load_segment(const hal::HalOps& ops,
                  Pmm& pmm,
                  hal::AspaceId aspace,
                  const uint8_t* elf_data,
                  size_t elf_size,
                  uint64_t p_offset,
                  uint64_t p_vaddr,
                  uint64_t p_filesz,
                  uint64_t p_memsz,
                  uint32_t p_flags,
                  uint64_t load_bias,
                  ElfLoadResult& res) {
    if (p_memsz == 0 || p_filesz > p_memsz || !checked_range(p_offset, p_filesz, elf_size)) {
        return false;
    }

    // Enforce W^X: reject ELF segments that are simultaneously writable and executable.
    if ((p_flags & kPfW) && (p_flags & kPfX)) {
        return false;
    }

    uint32_t map_flags = 0;
    if (p_flags & kPfR) map_flags |= hal::kMapRead;
    if (p_flags & kPfW) map_flags |= hal::kMapWrite;
    if (p_flags & kPfX) map_flags |= hal::kMapExec;

    if (p_vaddr + load_bias < p_vaddr) return false;
    const uint64_t vaddr = p_vaddr + load_bias;
    constexpr uint64_t kPgSz = Pmm::kPageSize;
    constexpr uint64_t kPgMask = kPgSz - 1ULL;
    const uint64_t vaddr_end = vaddr + p_memsz;
    if (vaddr_end < vaddr || vaddr_end > ~kPgMask) return false;
    const uint64_t seg_start = vaddr & ~kPgMask, seg_end = (vaddr_end + kPgMask) & ~kPgMask;
    if (sizeof(hal::VirtAddr) == 4 && (vaddr > 0xFFFFFFFFULL || seg_end > 0xFFFFF000ULL)) {
        return false;
    }
    uint64_t load_end = seg_end;

    // Large zero-initialized .bss (pure or tail of .data+.bss, > 256 KiB): defer to a demand-paged anonymous VMA.
    if (ops.aspace_query_page != nullptr && (map_flags & hal::kMapExec) == 0 && res.bss_start == 0) {
        const uint64_t data_end = (p_filesz == 0) ? seg_start : ((vaddr + p_filesz + kPgMask) & ~kPgMask);
        if (seg_end > data_end && seg_end - data_end > 256ULL * 1024) {
            res.bss_start = static_cast<hal::VirtAddr>(data_end);
            res.bss_end   = static_cast<hal::VirtAddr>(seg_end);
            if (res.bss_end > res.max_vaddr) res.max_vaddr = res.bss_end;
            load_end = data_end;
            if (load_end <= seg_start) return true;
        }
    }

    if (load_end - seg_start > static_cast<uint64_t>(kMaxElfPages) * static_cast<uint64_t>(Pmm::kPageSize)) {
        return false;
    }

    for (uint64_t page_va = seg_start; page_va < load_end; page_va += kPgSz) {
        size_t existing_idx = 0;
        hal::PhysAddr pa = find_loaded_pa(res, static_cast<hal::VirtAddr>(page_va), &existing_idx);
        if (pa != 0) {
            const uint32_t combined = static_cast<uint32_t>(res.flags[existing_idx]) | map_flags;
            if ((combined & hal::kMapWrite) && (combined & hal::kMapExec)) {
                return false;
            }
            if (combined != res.flags[existing_idx]) {
                if (!ops.aspace_map_page(aspace, static_cast<hal::VirtAddr>(page_va), pa, combined)) {
                    return false;
                }
                res.flags[existing_idx] = static_cast<uint8_t>(combined);
            }
        } else {
            if (res.page_count >= kMaxElfPages) {
                return false;
            }
            pa = pmm.alloc_page();
            if (pa == 0) {
                return false;
            }
            ops.phys_zero(pa, Pmm::kPageSize);
            if (!ops.aspace_map_page(aspace, static_cast<hal::VirtAddr>(page_va), pa, map_flags)) {
                pmm.free_page(pa);
                return false;
            }
            res.pages[res.page_count] = pa;
            res.vas[res.page_count] = static_cast<hal::VirtAddr>(page_va);
            res.flags[res.page_count] = static_cast<uint8_t>(map_flags);
            ++res.page_count;
        }

        // Copy overlapping file bytes into this physical page.
        const uint64_t file_start = vaddr, file_end = vaddr + p_filesz;
        const uint64_t copy_lo = page_va > file_start ? page_va : file_start;
        const uint64_t copy_hi = (page_va + kPgSz) < file_end ? (page_va + kPgSz) : file_end;
        if (copy_hi > copy_lo) {
            const size_t page_off = static_cast<size_t>(copy_lo - page_va);
            const size_t file_off = static_cast<size_t>(p_offset + (copy_lo - vaddr));
            const size_t copy_len = static_cast<size_t>(copy_hi - copy_lo);
            ops.phys_write(pa + page_off, elf_data + file_off, copy_len);
        }
    }

    if (seg_end > res.max_vaddr) {
        res.max_vaddr = static_cast<hal::VirtAddr>(seg_end);
    }
    return true;
}

template <typename Phdr>
bool vaddr_to_file_off(const uint8_t* elf_data,
                       size_t elf_size,
                       uint64_t phoff,
                       uint16_t phentsize,
                       uint16_t phnum,
                       uint64_t vaddr,
                       size_t len,
                       size_t& out_off) {
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint64_t off64 = phoff + static_cast<uint64_t>(i) * phentsize;
        if (off64 < phoff || !checked_range(off64, sizeof(Phdr), elf_size)) return false;
        const auto* ph = reinterpret_cast<const Phdr*>(elf_data + static_cast<size_t>(off64));
        if (ph->p_type != kPtLoad) continue;
        if (vaddr >= ph->p_vaddr && checked_range(vaddr - ph->p_vaddr, len, ph->p_filesz)) {
            const uint64_t foff = ph->p_offset + (vaddr - ph->p_vaddr);
            if (foff >= ph->p_offset && checked_range(foff, len, elf_size)) {
                out_off = static_cast<size_t>(foff);
                return true;
            }
        }
    }
    return false;
}

template <typename WordT, typename Phdr, typename Dyn, typename Rel, typename Rela>
bool apply_pie_relocs(const hal::HalOps& ops,
                      const uint8_t* elf_data,
                      size_t elf_size,
                      uint16_t machine,
                      uint64_t phoff,
                      uint16_t phentsize,
                      uint16_t phnum,
                      uint64_t load_bias,
                      const ElfLoadResult& res) {
    const Phdr* dyn_ph = nullptr;
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint64_t off64 = phoff + static_cast<uint64_t>(i) * phentsize;
        if (off64 < phoff || !checked_range(off64, sizeof(Phdr), elf_size)) return false;
        const auto* ph = reinterpret_cast<const Phdr*>(elf_data + static_cast<size_t>(off64));
        if (ph->p_type == kPtDynamic) {
            dyn_ph = ph;
            break;
        }
    }
    if (!dyn_ph) return true;
    if (!checked_range(dyn_ph->p_offset, dyn_ph->p_filesz, elf_size)) return false;

    uint64_t rela_va = 0, rela_sz = 0, rela_ent = sizeof(Rela);
    uint64_t rel_va = 0, rel_sz = 0, rel_ent = sizeof(Rel);
    uint64_t pltgot_va = 0, mips_local_gotno = 0;

    const size_t dyn_count = static_cast<size_t>(dyn_ph->p_filesz) / sizeof(Dyn);
    const auto* dyns = reinterpret_cast<const Dyn*>(elf_data + dyn_ph->p_offset);
    for (size_t i = 0; i < dyn_count; ++i) {
        const uint64_t tag = static_cast<uint64_t>(dyns[i].d_tag);
        if (tag == kDtNull) break;
        switch (tag) {
            case kDtRela:           rela_va = dyns[i].d_val; break;
            case kDtRelasz:         rela_sz = dyns[i].d_val; break;
            case kDtRelaent:        if (dyns[i].d_val != 0) rela_ent = dyns[i].d_val; break;
            case kDtRel:            rel_va = dyns[i].d_val; break;
            case kDtRelsz:          rel_sz = dyns[i].d_val; break;
            case kDtRelent:         if (dyns[i].d_val != 0) rel_ent = dyns[i].d_val; break;
            case kDtPltgot:         pltgot_va = dyns[i].d_val; break;
            case kDtMipsLocalGotno: mips_local_gotno = dyns[i].d_val; break;
            default: break;
        }
    }

    constexpr bool kIs64 = (sizeof(WordT) == 8);

    // Apply DT_RELA relative relocations (riscv64, aarch64, x86_64, ppc).
    if (rela_va != 0 && rela_sz != 0) {
        if (rela_ent < sizeof(Rela) || rela_ent > rela_sz || rela_sz > elf_size) return false;
        size_t table_off = 0;
        if (!vaddr_to_file_off<Phdr>(elf_data, elf_size, phoff, phentsize, phnum,
                                     rela_va, static_cast<size_t>(rela_sz), table_off)) {
            return false;
        }
        for (uint64_t pos = 0; pos <= rela_sz - sizeof(Rela); ) {
            const auto* r = reinterpret_cast<const Rela*>(elf_data + table_off + static_cast<size_t>(pos));
            if (!is_relative_reloc(machine, static_cast<uint64_t>(r->r_info), kIs64)) {
                return false;
            }
            const uint64_t target64 = load_bias + r->r_offset;
            if (target64 < load_bias || (!kIs64 && target64 > 0xFFFFFFFFULL)) return false;
            const hal::VirtAddr target_va = static_cast<hal::VirtAddr>(target64);
            const WordT patched = static_cast<WordT>(load_bias + static_cast<uint64_t>(r->r_addend));
            if (!write_loaded_bytes(ops, res, target_va, &patched, sizeof(patched))) return false;
            if (pos > rela_sz - rela_ent) break;
            pos += rela_ent;
        }
    }

    // Apply DT_REL relative relocations (x86, mips64).
    if (rel_va != 0 && rel_sz != 0) {
        if (rel_ent < sizeof(Rel) || rel_ent > rel_sz || rel_sz > elf_size) return false;
        size_t table_off = 0;
        if (!vaddr_to_file_off<Phdr>(elf_data, elf_size, phoff, phentsize, phnum,
                                     rel_va, static_cast<size_t>(rel_sz), table_off)) {
            return false;
        }
        for (uint64_t pos = 0; pos <= rel_sz - sizeof(Rel); ) {
            const auto* r = reinterpret_cast<const Rel*>(elf_data + table_off + static_cast<size_t>(pos));
            if (!is_relative_reloc(machine, static_cast<uint64_t>(r->r_info), kIs64)) {
                return false;
            }
            const uint64_t target64 = load_bias + r->r_offset;
            if (target64 < load_bias || (!kIs64 && target64 > 0xFFFFFFFFULL)) return false;
            const hal::VirtAddr target_va = static_cast<hal::VirtAddr>(target64);
            WordT addend = 0;
            size_t addend_off = 0;
            if (vaddr_to_file_off<Phdr>(elf_data, elf_size, phoff, phentsize, phnum,
                                        r->r_offset, sizeof(WordT), addend_off)) {
                const uint8_t* p = elf_data + addend_off;
                uint8_t* dst = reinterpret_cast<uint8_t*>(&addend);
                for (size_t b = 0; b < sizeof(WordT); ++b) dst[b] = p[b];
            }
            const WordT patched = static_cast<WordT>(addend + static_cast<WordT>(load_bias));
            if (!write_loaded_bytes(ops, res, target_va, &patched, sizeof(patched))) return false;
            if (pos > rel_sz - rel_ent) break;
            pos += rel_ent;
        }
    }

    // MIPS64 SVR4 PIE local GOT entries [2 .. DT_MIPS_LOCAL_GOTNO - 1] need +load_bias.
    if (machine == kEmMips && pltgot_va != 0 && mips_local_gotno > 2) {
        constexpr uint64_t kMaxGotEntries = static_cast<uint64_t>(kMaxElfPages) * (Pmm::kPageSize / sizeof(WordT));
        if (mips_local_gotno > kMaxGotEntries) return false;
        for (uint64_t i = 2; i < mips_local_gotno; ++i) {
            const uint64_t byte_off = i * sizeof(WordT);
            const uint64_t entry_vaddr = pltgot_va + byte_off;
            if (entry_vaddr < pltgot_va) return false;
            const uint64_t target64 = load_bias + entry_vaddr;
            if (target64 < load_bias || (!kIs64 && target64 > 0xFFFFFFFFULL)) return false;
            const hal::VirtAddr target_va = static_cast<hal::VirtAddr>(target64);
            WordT cur = 0;
            size_t cur_off = 0;
            if (vaddr_to_file_off<Phdr>(elf_data, elf_size, phoff, phentsize, phnum,
                                        entry_vaddr, sizeof(WordT), cur_off)) {
                const uint8_t* p = elf_data + cur_off;
                uint8_t* dst = reinterpret_cast<uint8_t*>(&cur);
                for (size_t b = 0; b < sizeof(WordT); ++b) dst[b] = p[b];
            }
            const WordT patched = static_cast<WordT>(cur + static_cast<WordT>(load_bias));
            if (!write_loaded_bytes(ops, res, target_va, &patched, sizeof(patched))) return false;
        }
    }

    return true;
}

} // namespace

constexpr uint16_t host_elf_machine() {
#if defined(__x86_64__)
    return 62u;  // EM_X86_64
#elif defined(__i386__)
    return 3u;   // EM_386
#elif defined(__aarch64__)
    return 183u; // EM_AARCH64
#elif defined(__riscv)
    return 243u; // EM_RISCV
#elif defined(__sparc__)
    return 43u;  // EM_SPARCV9
#elif defined(__powerpc64__)
    return 21u;  // EM_PPC64
#elif defined(__powerpc__)
    return 20u;  // EM_PPC
#elif defined(__mips__)
    return 8u;   // EM_MIPS
#else
    return 0u;
#endif
}

ElfLoadResult load_elf(const hal::HalOps& ops,
                       Pmm& pmm,
                       hal::AspaceId aspace,
                       const uint8_t* elf_data,
                       size_t elf_size,
                       hal::VirtAddr pie_bias) {
    ElfLoadResult res{};
    if (!elf_data || elf_size < 16) {
        return res;
    }
    if (elf_data[0] != 0x7F || elf_data[1] != 'E' || elf_data[2] != 'L' || elf_data[3] != 'F') {
        return res;
    }

    const uint8_t elf_class = elf_data[4];
    if (elf_class == 1 && sizeof(hal::Word) == 4) {
        if (elf_size < sizeof(Elf32Ehdr)) return res;
        const auto* eh = reinterpret_cast<const Elf32Ehdr*>(elf_data);
        if (eh->e_machine != host_elf_machine()) return res;
        if (eh->e_type != kEtExec && eh->e_type != kEtDyn) return res;
        if (eh->e_phnum > 0 && eh->e_phentsize < sizeof(Elf32Phdr)) return res;
        const bool is_pie = (eh->e_type == kEtDyn);
        const uint64_t bias = is_pie
            ? (pie_bias != 0 ? static_cast<uint64_t>(pie_bias) : 0x10040000ULL)
            : 0ULL;
        for (uint16_t i = 0; i < eh->e_phnum; ++i) {
            const uint64_t off64 = static_cast<uint64_t>(eh->e_phoff) + static_cast<uint64_t>(i) * eh->e_phentsize;
            if (!checked_range(off64, sizeof(Elf32Phdr), elf_size)) {
                cleanup_loaded_pages(ops, pmm, aspace, res);
                return res;
            }
            const auto* ph = reinterpret_cast<const Elf32Phdr*>(elf_data + static_cast<size_t>(off64));
            if (ph->p_type != kPtLoad) continue;
            if (!load_segment(ops, pmm, aspace, elf_data, elf_size,
                              ph->p_offset, ph->p_vaddr, ph->p_filesz, ph->p_memsz,
                              ph->p_flags, bias, res)) {
                cleanup_loaded_pages(ops, pmm, aspace, res);
                return res;
            }
        }
        if (is_pie && !apply_pie_relocs<uint32_t, Elf32Phdr, Elf32Dyn, Elf32Rel, Elf32Rela>(
                ops, elf_data, elf_size, eh->e_machine, eh->e_phoff, eh->e_phentsize, eh->e_phnum, bias, res)) {
            cleanup_loaded_pages(ops, pmm, aspace, res);
            return res;
        }
        const uint64_t entry64 = bias + eh->e_entry;
        if (entry64 < bias || entry64 > 0xFFFFFFFFULL) {
            cleanup_loaded_pages(ops, pmm, aspace, res);
            return res;
        }
        res.is_pie = is_pie;
        res.load_bias = static_cast<hal::VirtAddr>(bias);
        res.entry = static_cast<hal::VirtAddr>(entry64);
        res.ok = true;
        return res;
    }

    if (elf_class == 2 && sizeof(hal::Word) == 8) {
        if (elf_size < sizeof(Elf64Ehdr)) return res;
        const auto* eh = reinterpret_cast<const Elf64Ehdr*>(elf_data);
        if (eh->e_machine != host_elf_machine()) return res;
        if (eh->e_type != kEtExec && eh->e_type != kEtDyn) return res;
        if (eh->e_phnum > 0 && eh->e_phentsize < sizeof(Elf64Phdr)) return res;
        const bool is_pie = (eh->e_type == kEtDyn);
        const uint64_t bias = is_pie
            ? (pie_bias != 0 ? static_cast<uint64_t>(pie_bias) : 0x0000001000040000ULL)
            : 0ULL;
        for (uint16_t i = 0; i < eh->e_phnum; ++i) {
            const uint64_t off64 = eh->e_phoff + static_cast<uint64_t>(i) * eh->e_phentsize;
            if (off64 < eh->e_phoff || !checked_range(off64, sizeof(Elf64Phdr), elf_size)) {
                cleanup_loaded_pages(ops, pmm, aspace, res);
                return res;
            }
            const auto* ph = reinterpret_cast<const Elf64Phdr*>(elf_data + static_cast<size_t>(off64));
            if (ph->p_type != kPtLoad) continue;
            if (!load_segment(ops, pmm, aspace, elf_data, elf_size,
                              ph->p_offset, ph->p_vaddr, ph->p_filesz, ph->p_memsz,
                              ph->p_flags, bias, res)) {
                cleanup_loaded_pages(ops, pmm, aspace, res);
                return res;
            }
        }
        if (is_pie && !apply_pie_relocs<uint64_t, Elf64Phdr, Elf64Dyn, Elf64Rel, Elf64Rela>(
                ops, elf_data, elf_size, eh->e_machine, eh->e_phoff, eh->e_phentsize, eh->e_phnum, bias, res)) {
            cleanup_loaded_pages(ops, pmm, aspace, res);
            return res;
        }
        const uint64_t entry64 = bias + eh->e_entry;
        if (entry64 < bias) {
            cleanup_loaded_pages(ops, pmm, aspace, res);
            return res;
        }
        res.is_pie = is_pie;
        res.load_bias = static_cast<hal::VirtAddr>(bias);
        res.entry = static_cast<hal::VirtAddr>(entry64);
        res.ok = true;
        return res;
    }

    return res;
}

} // namespace kern
