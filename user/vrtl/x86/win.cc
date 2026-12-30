// vrtl: Win32 user-space runtime core (TEB/PEB, thunks, arena allocator, callbacks, dispatch)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "win.h"

#include "hw/x86_regs.h"
#include "libc/fcntl.h"
#include "libc/stdio.h"
#include "libc/stdlib.h"
#include "libc/string.h"
#include "libc/sys/stat.h"
#include "libc/time.h"
#include "libc/unistd.h"

#include <algorithm>

namespace vrtl {

namespace {

uint64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<uint64_t>(ts.tv_nsec);
}

} // namespace

Win::Win(Vm& vm, Console& console, bool allow_window, bool allow_sound)
    : _vm(vm), _console(console), _allow_window(allow_window), _allow_sound(allow_sound) {
    usr::ring_init(_audio_ring);
    _handles.emplace_back(); // slot 0 reserved (invalid handle)
}

Win::~Win() {
    stop_dsound_worker();
    d3d_shutdown();
    destroy_gl_context();
    for (MappedView& mv : _mapped_views) {
        if (mv.fd >= 0) {
            ::close(mv.fd);
            mv.fd = -1;
        }
    }
    for (size_t i = 1; i < _handles.size(); ++i) {
        if ((_handles[i].kind == HandleKind::kFile || _handles[i].kind == HandleKind::kMapping ||
             _handles[i].kind == HandleKind::kSocket) &&
            _handles[i].fd >= 0) {
            ::close(_handles[i].fd);
            _handles[i].fd = -1;
        }
    }
    for (int d = 0; d < 26; ++d) {
        if (_drives[d].dir_fd >= 0) {
            ::close(_drives[d].dir_fd);
            _drives[d].dir_fd = -1;
        }
    }
    if (_exe_dir_fd >= 0) {
        ::close(_exe_dir_fd);
        _exe_dir_fd = -1;
    }
}

std::string Win::to_lower(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool Win::wildcard_match(const char* pat, const char* str) {
    if (!pat || !str) return false;
    const char* star_pat = nullptr;
    const char* star_str = nullptr;
    while (*str) {
        if (*pat == '*') {
            while (*pat == '*') ++pat;
            star_pat = pat;
            star_str = str;
        } else if (*pat == '?') {
            ++pat;
            ++str;
        } else {
            char a = *pat, b = *str;
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
            if (a && a == b) {
                ++pat;
                ++str;
            } else if (star_pat) {
                pat = star_pat;
                str = ++star_str;
            } else {
                return false;
            }
        }
    }
    while (*pat == '*') ++pat;
    return *pat == '\0';
}

bool Win::is_pe32(const char* path) {
    if (!path || !*path) return false;
    const int fd = ::open(path, O_RDONLY);
    if (fd < 0) return false;
    uint8_t dos[64]{};
    const ssize_t n = ::read(fd, dos, sizeof(dos));
    if (n < 64 || dos[0] != 'M' || dos[1] != 'Z') {
        ::close(fd);
        return false;
    }
    uint32_t pe_off = 0;
    memcpy(&pe_off, dos + 0x3C, 4);
    if (pe_off < 64 || pe_off > (1u << 24)) {
        ::close(fd);
        return false;
    }
    uint8_t pe[28]{};
    if (::lseek(fd, static_cast<off_t>(pe_off), SEEK_SET) < 0 || ::read(fd, pe, sizeof(pe)) < 26) {
        ::close(fd);
        return false;
    }
    ::close(fd);
    if (pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0) return false;
    uint16_t machine = 0, opt_magic = 0;
    memcpy(&machine, pe + 4, 2);
    memcpy(&opt_magic, pe + 24, 2);
    return machine == 0x014Cu && opt_magic == 0x010Bu; // i386 PE32
}

uint8_t* Win::gptr(uint32_t va, uint32_t len) const {
    if (!_base || va == 0) return nullptr;
    if (static_cast<uint64_t>(va) + len > _arena_size) return nullptr;
    return _base + va;
}

uint8_t Win::rd8(uint32_t va) const {
    const uint8_t* p = gptr(va, 1u);
    return p ? *p : 0u;
}

uint16_t Win::rd16(uint32_t va) const {
    const uint8_t* p = gptr(va, 2u);
    if (!p) return 0u;
    uint16_t v = 0;
    memcpy(&v, p, 2u);
    return v;
}

uint32_t Win::rd32(uint32_t va) const {
    const uint8_t* p = gptr(va, 4u);
    if (!p) return 0u;
    uint32_t v = 0;
    memcpy(&v, p, 4u);
    return v;
}

void Win::wr8(uint32_t va, uint8_t v) {
    if (uint8_t* p = gptr(va, 1u)) *p = v;
}

void Win::wr16(uint32_t va, uint16_t v) {
    if (uint8_t* p = gptr(va, 2u)) memcpy(p, &v, 2u);
}

void Win::wr32(uint32_t va, uint32_t v) {
    if (uint8_t* p = gptr(va, 4u)) memcpy(p, &v, 4u);
}

std::string Win::read_cstr(uint32_t va, size_t max_len) const {
    if (!_base || va == 0 || va >= _arena_size) return {};
    const size_t avail = static_cast<size_t>(_arena_size - va);
    const size_t lim = avail < max_len ? avail : max_len;
    const char* s = reinterpret_cast<const char*>(_base + va);
    size_t len = 0;
    while (len < lim && s[len] != '\0') ++len;
    return std::string(s, len);
}

std::string Win::read_wstr_ascii(uint32_t va, size_t max_chars) const {
    if (!_base || va == 0 || va >= _arena_size) return {};
    std::string out;
    for (size_t i = 0; i < max_chars; ++i) {
        const uint16_t c = rd16(va + static_cast<uint32_t>(i * 2u));
        if (c == 0) break;
        out.push_back(c < 128u ? static_cast<char>(c) : '?');
    }
    return out;
}

uint32_t Win::write_cstr(uint32_t va, uint32_t cap, const std::string& s) {
    if (!va || !cap) return 0;
    const uint32_t n = s.size() < cap - 1u ? static_cast<uint32_t>(s.size()) : cap - 1u;
    uint8_t* dst = gptr(va, n + 1u);
    if (!dst) return 0;
    if (n) memcpy(dst, s.data(), n);
    dst[n] = '\0';
    return n;
}

uint32_t Win::write_wstr_ascii(uint32_t va, uint32_t cap_chars, const std::string& s) {
    if (!va || !cap_chars) return 0;
    const uint32_t n = s.size() < cap_chars - 1u ? static_cast<uint32_t>(s.size()) : cap_chars - 1u;
    for (uint32_t i = 0; i < n; ++i) wr16(va + i * 2u, static_cast<uint8_t>(s[i]));
    wr16(va + n * 2u, 0);
    return n;
}

uint32_t Win::arg(const abi::x86::VmRegs& regs, uint32_t index) const {
    return rd32(static_cast<uint32_t>(regs.rsp) + 4u + index * 4u);
}

uint32_t Win::vm_alloc(uint32_t prefer_va, uint32_t size, uint32_t align) {
    if (prefer_va != 0 && prefer_va < kExeDefaultVa) return 0;
    if (size > 0xFFFFF000u || static_cast<uint64_t>(size) > _arena_size) return 0;
    if (size == 0) size = 4096u;
    if (align < 4096u) align = 4096u;
    if ((align & (align - 1u)) != 0 || align > 0x10000000u) align = 4096u;
    const uint64_t aligned_sz64 = (static_cast<uint64_t>(size) + 4095ull) & ~4095ull;
    if (aligned_sz64 == 0 || aligned_sz64 > 0xFFFFF000ull || aligned_sz64 > _arena_size) return 0;
    const uint32_t aligned_sz = static_cast<uint32_t>(aligned_sz64);

    auto insert_sorted_vm = [&](VmBlock blk) {
        auto it = std::lower_bound(_vm_blocks.begin(), _vm_blocks.end(), blk.va,
                                   [](const VmBlock& b, uint32_t v) { return b.va < v; });
        const size_t idx = static_cast<size_t>(it - _vm_blocks.begin());
        _vm_blocks.insert(it, blk);
        if (blk.free) {
            if (idx + 1u < _vm_blocks.size() && _vm_blocks[idx + 1u].free &&
                static_cast<uint64_t>(_vm_blocks[idx].va) + _vm_blocks[idx].size == _vm_blocks[idx + 1u].va) {
                _vm_blocks[idx].size += _vm_blocks[idx + 1u].size;
                _vm_blocks.erase(_vm_blocks.begin() + static_cast<ptrdiff_t>(idx + 1u));
            }
            if (idx > 0u && _vm_blocks[idx - 1u].free &&
                static_cast<uint64_t>(_vm_blocks[idx - 1u].va) + _vm_blocks[idx - 1u].size == _vm_blocks[idx].va) {
                _vm_blocks[idx - 1u].size += _vm_blocks[idx].size;
                _vm_blocks.erase(_vm_blocks.begin() + static_cast<ptrdiff_t>(idx));
            }
        }
    };

    if (prefer_va >= kExeDefaultVa && (prefer_va & (align - 1u)) == 0 &&
        static_cast<uint64_t>(prefer_va) + aligned_sz <= _arena_size) {
        const uint64_t req_end = static_cast<uint64_t>(prefer_va) + aligned_sz;
        bool clash = false;
        for (const VmBlock& b : _vm_blocks) {
            if (b.va >= req_end) break;
            const uint64_t b_end = static_cast<uint64_t>(b.va) + b.size;
            if (b_end <= prefer_va) continue;
            if (!b.free) {
                clash = true;
                break;
            }
        }
        if (!clash) {
            // Split or remove any overlapped free blocks to preserve non-overlapping sorted invariant
            for (size_t i = 0; i < _vm_blocks.size();) {
                VmBlock& b = _vm_blocks[i];
                if (b.va >= req_end) break;
                const uint64_t b_end = static_cast<uint64_t>(b.va) + b.size;
                if (b_end <= prefer_va) { ++i; continue; }
                const uint32_t orig_va = b.va;
                const uint64_t orig_end = b_end;
                const bool has_left = orig_va < prefer_va;
                const bool has_right = orig_end > req_end;
                if (has_left && has_right) {
                    b.size = prefer_va - orig_va;
                    _vm_blocks.insert(_vm_blocks.begin() + static_cast<ptrdiff_t>(i + 1u),
                                      {static_cast<uint32_t>(req_end), static_cast<uint32_t>(orig_end - req_end), true});
                    i += 2u;
                } else if (has_left) {
                    b.size = prefer_va - orig_va;
                    ++i;
                } else if (has_right) {
                    b.va = static_cast<uint32_t>(req_end);
                    b.size = static_cast<uint32_t>(orig_end - req_end);
                    ++i;
                } else {
                    _vm_blocks.erase(_vm_blocks.begin() + static_cast<ptrdiff_t>(i));
                }
            }
            if (prefer_va >= kHeapRegionVa) {
                if (prefer_va > _next_vm_va) {
                    insert_sorted_vm({_next_vm_va, prefer_va - _next_vm_va, true});
                }
                if (req_end > _next_vm_va) _next_vm_va = static_cast<uint32_t>(req_end);
            }
            insert_sorted_vm({prefer_va, aligned_sz, false});
            memset(_base + prefer_va, 0, aligned_sz);
            return prefer_va;
        }
    }
    // Reuse (and split if oversized) an aligned free block
    for (size_t i = 0; i < _vm_blocks.size(); ++i) {
        VmBlock& b = _vm_blocks[i];
        if (!b.free) continue;
        const uint64_t cand64 = (static_cast<uint64_t>(b.va) + align - 1ull) & ~static_cast<uint64_t>(align - 1u);
        if (cand64 < b.va || cand64 > 0xFFFFF000ull) continue;
        const uint64_t lead64 = cand64 - b.va;
        if (lead64 > b.size || b.size - lead64 < aligned_sz) continue;
        const uint32_t cand = static_cast<uint32_t>(cand64);
        const uint32_t lead = static_cast<uint32_t>(lead64);
        const uint32_t tail_sz = b.size - lead - aligned_sz;
        const uint32_t orig_va = b.va;
        if (lead > 0 && tail_sz > 0) {
            b.size = lead;
            _vm_blocks.insert(_vm_blocks.begin() + static_cast<ptrdiff_t>(i + 1u), {cand, aligned_sz, false});
            _vm_blocks.insert(_vm_blocks.begin() + static_cast<ptrdiff_t>(i + 2u), {cand + aligned_sz, tail_sz, true});
        } else if (lead > 0) {
            b.size = lead;
            _vm_blocks.insert(_vm_blocks.begin() + static_cast<ptrdiff_t>(i + 1u), {cand, aligned_sz, false});
        } else if (tail_sz > 0) {
            b.size = aligned_sz;
            b.free = false;
            _vm_blocks.insert(_vm_blocks.begin() + static_cast<ptrdiff_t>(i + 1u), {orig_va + aligned_sz, tail_sz, true});
        } else {
            b.free = false;
        }
        memset(_base + cand, 0, aligned_sz);
        return cand;
    }
    const uint64_t va64 = (static_cast<uint64_t>(_next_vm_va) + align - 1ull) & ~static_cast<uint64_t>(align - 1u);
    if (va64 + aligned_sz > _arena_size || va64 + aligned_sz > 0xFFFFF000ull) return 0;
    const uint32_t va = static_cast<uint32_t>(va64);
    if (va > _next_vm_va) insert_sorted_vm({_next_vm_va, va - _next_vm_va, true});
    _next_vm_va = va + aligned_sz;
    memset(_base + va, 0, aligned_sz);
    insert_sorted_vm({va, aligned_sz, false});
    return va;
}

bool Win::vm_free(uint32_t va) {
    auto it = std::lower_bound(_vm_blocks.begin(), _vm_blocks.end(), va,
                               [](const VmBlock& b, uint32_t v) { return b.va < v; });
    if (it == _vm_blocks.end() || it->va != va || it->free) return false;
    size_t i = static_cast<size_t>(it - _vm_blocks.begin());
    _vm_blocks[i].free = true;
    if (i + 1u < _vm_blocks.size() && _vm_blocks[i + 1u].free &&
        static_cast<uint64_t>(_vm_blocks[i].va) + _vm_blocks[i].size == _vm_blocks[i + 1u].va) {
        _vm_blocks[i].size += _vm_blocks[i + 1u].size;
        _vm_blocks.erase(_vm_blocks.begin() + static_cast<ptrdiff_t>(i + 1u));
    }
    if (i > 0u && _vm_blocks[i - 1u].free &&
        static_cast<uint64_t>(_vm_blocks[i - 1u].va) + _vm_blocks[i - 1u].size == _vm_blocks[i].va) {
        _vm_blocks[i - 1u].size += _vm_blocks[i].size;
        _vm_blocks.erase(_vm_blocks.begin() + static_cast<ptrdiff_t>(i));
    }
    while (!_vm_blocks.empty() && _vm_blocks.back().free &&
           static_cast<uint64_t>(_vm_blocks.back().va) + _vm_blocks.back().size == _next_vm_va &&
           _vm_blocks.back().va >= kHeapRegionVa) {
        _next_vm_va = _vm_blocks.back().va;
        _vm_blocks.pop_back();
    }
    return true;
}

uint32_t Win::heap_new_node() {
    if (_heap_nodes.empty()) _heap_nodes.push_back(HeapNode{}); // index 0 = kHeapNoNode sentinel
    if (!_heap_free_nodes.empty()) {
        const uint32_t idx = _heap_free_nodes.back();
        _heap_free_nodes.pop_back();
        _heap_nodes[idx] = HeapNode{};
        return idx;
    }
    const uint32_t idx = static_cast<uint32_t>(_heap_nodes.size());
    _heap_nodes.push_back(HeapNode{});
    return idx;
}

void Win::heap_release_node(uint32_t idx) {
    _heap_nodes[idx] = HeapNode{};
    _heap_free_nodes.push_back(idx);
}

void Win::heap_free_link(uint32_t idx) {
    const uint32_t b = heap_bin_for(_heap_nodes[idx].size);
    const uint32_t head = _heap_bins[b];
    _heap_nodes[idx].prev_free = kHeapNoNode;
    _heap_nodes[idx].next_free = head;
    if (head != kHeapNoNode) _heap_nodes[head].prev_free = idx;
    _heap_bins[b] = idx;
    _heap_bin_mask |= (1u << b);
}

void Win::heap_free_unlink(uint32_t idx) {
    const uint32_t b = heap_bin_for(_heap_nodes[idx].size);
    const uint32_t pf = _heap_nodes[idx].prev_free;
    const uint32_t nf = _heap_nodes[idx].next_free;
    if (pf != kHeapNoNode) _heap_nodes[pf].next_free = nf;
    else _heap_bins[b] = nf;
    if (nf != kHeapNoNode) _heap_nodes[nf].prev_free = pf;
    if (_heap_bins[b] == kHeapNoNode) _heap_bin_mask &= ~(1u << b);
    _heap_nodes[idx].prev_free = kHeapNoNode;
    _heap_nodes[idx].next_free = kHeapNoNode;
}

uint32_t Win::heap_alloc(uint32_t size, bool zero) {
    if (size > 0xFFFFF000u || static_cast<uint64_t>(size) > _arena_size) return 0;
    const uint64_t sz64 = size == 0 ? 16ull : ((static_cast<uint64_t>(size) + 15ull) & ~15ull);
    if (sz64 > 0xFFFFF000ull || sz64 > _arena_size) return 0;
    const uint32_t sz = static_cast<uint32_t>(sz64);

    uint32_t found = kHeapNoNode;
    if (_heap_bin_mask != 0) {
        const uint32_t b = heap_bin_for(sz);
        // Check a few entries in the exact size class for a tight fit.
        uint32_t cur = _heap_bins[b];
        for (uint32_t probe = 0; cur != kHeapNoNode && probe < 4u; ++probe) {
            if (_heap_nodes[cur].size >= sz) {
                found = cur;
                break;
            }
            cur = _heap_nodes[cur].next_free;
        }
        // Otherwise grab the head of the smallest non-empty larger bin in O(1) (guaranteed >= sz).
        if (found == kHeapNoNode && b + 1u < kHeapBins) {
            const uint32_t hi_mask = _heap_bin_mask & (~0u << (b + 1u));
            if (hi_mask != 0) {
                const uint32_t nb = static_cast<uint32_t>(__builtin_ctz(hi_mask));
                found = _heap_bins[nb];
            }
        }
        // Rare fallback: scan remaining blocks in bin b only if no larger bin is available.
        while (found == kHeapNoNode && cur != kHeapNoNode) {
            if (_heap_nodes[cur].size >= sz) {
                found = cur;
                break;
            }
            cur = _heap_nodes[cur].next_free;
        }
    }

    if (found != kHeapNoNode) {
        heap_free_unlink(found);
        const uint32_t va = _heap_nodes[found].va;
        const uint32_t rem = _heap_nodes[found].size - sz;
        _heap_nodes[found].free = false;
        if (rem >= 32u) {
            const uint32_t old_next = _heap_nodes[found].next_phys;
            _heap_nodes[found].size = sz;
            const uint32_t ridx = heap_new_node();
            _heap_nodes[ridx].va = va + sz;
            _heap_nodes[ridx].size = rem;
            _heap_nodes[ridx].prev_phys = found;
            _heap_nodes[ridx].next_phys = old_next;
            _heap_nodes[ridx].free = true;
            _heap_nodes[found].next_phys = ridx;
            if (old_next != kHeapNoNode) _heap_nodes[old_next].prev_phys = ridx;
            _heap_by_va[va + sz] = ridx;
            heap_free_link(ridx);
        }
        if (zero) memset(_base + va, 0, _heap_nodes[found].size);
        return va;
    }

    // Carve new 64 KiB+ chunk from virtual arena
    const uint64_t chunk64 = sz > 65536u ? ((static_cast<uint64_t>(sz) + 4095ull) & ~4095ull) : 65536ull;
    if (chunk64 > 0xFFFFF000ull || chunk64 > _arena_size) return 0;
    const uint32_t chunk = static_cast<uint32_t>(chunk64);
    const uint32_t base = vm_alloc(0, chunk, 4096u);
    if (!base) return 0;

    const uint32_t idx = heap_new_node();
    _heap_nodes[idx].va = base;
    _heap_nodes[idx].size = sz;
    _heap_nodes[idx].free = false;
    _heap_by_va[base] = idx;

    if (chunk > sz) {
        const uint32_t ridx = heap_new_node();
        const uint32_t rva = base + sz;
        uint32_t rsz = chunk - sz;
        _heap_nodes[ridx].va = rva;
        _heap_nodes[ridx].size = rsz;
        _heap_nodes[ridx].prev_phys = idx;
        _heap_nodes[ridx].free = true;
        _heap_nodes[idx].next_phys = ridx;
        _heap_by_va[rva] = ridx;
        // Coalesce right if another free chunk happens to start right at base + chunk
        auto it_next = _heap_by_va.find(base + chunk);
        if (it_next != _heap_by_va.end()) {
            const uint32_t nidx = it_next->second;
            if (_heap_nodes[nidx].free && _heap_nodes[nidx].prev_phys == kHeapNoNode) {
                heap_free_unlink(nidx);
                const uint32_t nnext = _heap_nodes[nidx].next_phys;
                _heap_nodes[ridx].size += _heap_nodes[nidx].size;
                _heap_nodes[ridx].next_phys = nnext;
                if (nnext != kHeapNoNode) _heap_nodes[nnext].prev_phys = ridx;
                _heap_by_va.erase(it_next);
                heap_release_node(nidx);
            }
        }
        heap_free_link(ridx);
    }
    if (zero) memset(_base + base, 0, sz);
    return base;
}

uint32_t Win::heap_realloc(uint32_t va, uint32_t new_size, bool zero) {
    if (!va) return heap_alloc(new_size, zero);
    if (new_size > 0xFFFFF000u || static_cast<uint64_t>(new_size) > _arena_size) return 0;
    const uint64_t sz64 = new_size == 0 ? 16ull : ((static_cast<uint64_t>(new_size) + 15ull) & ~15ull);
    if (sz64 > 0xFFFFF000ull || sz64 > _arena_size) return 0;
    const uint32_t want = static_cast<uint32_t>(sz64);
    auto it = _heap_by_va.find(va);
    if (it == _heap_by_va.end()) return 0;
    const uint32_t idx = it->second;
    if (_heap_nodes[idx].free) return 0;
    const uint32_t old_sz = _heap_nodes[idx].size;
    if (old_sz >= want) return va;

    // Fast O(1) in-place expansion into immediately following free physical block
    const uint32_t nxt = _heap_nodes[idx].next_phys;
    if (nxt != kHeapNoNode && _heap_nodes[nxt].free &&
        static_cast<uint64_t>(va) + old_sz == _heap_nodes[nxt].va) {
        const uint32_t need = want - old_sz;
        if (_heap_nodes[nxt].size >= need) {
            heap_free_unlink(nxt);
            const uint32_t rem = _heap_nodes[nxt].size - need;
            if (rem >= 32u) {
                _heap_by_va.erase(_heap_nodes[nxt].va);
                _heap_nodes[idx].size = want;
                _heap_nodes[nxt].va += need;
                _heap_nodes[nxt].size = rem;
                _heap_by_va[_heap_nodes[nxt].va] = nxt;
                heap_free_link(nxt);
            } else {
                const uint32_t nnext = _heap_nodes[nxt].next_phys;
                _heap_nodes[idx].size += _heap_nodes[nxt].size;
                _heap_nodes[idx].next_phys = nnext;
                if (nnext != kHeapNoNode) _heap_nodes[nnext].prev_phys = idx;
                _heap_by_va.erase(_heap_nodes[nxt].va);
                heap_release_node(nxt);
            }
            if (zero) memset(_base + va + old_sz, 0, _heap_nodes[idx].size - old_sz);
            return va;
        }
    }
    const uint32_t nv = heap_alloc(new_size, zero);
    if (!nv) return 0;
    if (old_sz) memcpy(_base + nv, _base + va, old_sz);
    heap_free(va);
    return nv;
}

bool Win::heap_free(uint32_t va) {
    if (!va) return true;
    auto it = _heap_by_va.find(va);
    if (it == _heap_by_va.end()) return false;
    uint32_t idx = it->second;
    if (_heap_nodes[idx].free) return false;
    _heap_nodes[idx].free = true;

    // Coalesce with immediately following free block
    const uint32_t nxt = _heap_nodes[idx].next_phys;
    if (nxt != kHeapNoNode && _heap_nodes[nxt].free &&
        static_cast<uint64_t>(_heap_nodes[idx].va) + _heap_nodes[idx].size == _heap_nodes[nxt].va) {
        heap_free_unlink(nxt);
        const uint32_t nnext = _heap_nodes[nxt].next_phys;
        _heap_nodes[idx].size += _heap_nodes[nxt].size;
        _heap_nodes[idx].next_phys = nnext;
        if (nnext != kHeapNoNode) _heap_nodes[nnext].prev_phys = idx;
        _heap_by_va.erase(_heap_nodes[nxt].va);
        heap_release_node(nxt);
    }
    // Coalesce with immediately preceding free block
    const uint32_t prv = _heap_nodes[idx].prev_phys;
    if (prv != kHeapNoNode && _heap_nodes[prv].free &&
        static_cast<uint64_t>(_heap_nodes[prv].va) + _heap_nodes[prv].size == _heap_nodes[idx].va) {
        heap_free_unlink(prv);
        const uint32_t inext = _heap_nodes[idx].next_phys;
        _heap_nodes[prv].size += _heap_nodes[idx].size;
        _heap_nodes[prv].next_phys = inext;
        if (inext != kHeapNoNode) _heap_nodes[inext].prev_phys = prv;
        _heap_by_va.erase(_heap_nodes[idx].va);
        heap_release_node(idx);
        idx = prv;
    }
    heap_free_link(idx);
    return true;
}

uint32_t Win::heap_size(uint32_t va) const {
    auto it = _heap_by_va.find(va);
    if (it != _heap_by_va.end() && !_heap_nodes[it->second].free) return _heap_nodes[it->second].size;
    return 0;
}

uint32_t Win::alloc_handle(HandleObj&& obj) {
    constexpr size_t kMaxHandles = 4096u;
    for (size_t i = 1; i < _handles.size(); ++i) {
        if (_handles[i].kind == HandleKind::kNone) {
            _handles[i] = std::move(obj);
            return static_cast<uint32_t>((i << 2) + 0x100u);
        }
    }
    if (_handles.size() >= kMaxHandles) return 0u;
    const size_t idx = _handles.size();
    _handles.push_back(std::move(obj));
    return static_cast<uint32_t>((idx << 2) + 0x100u);
}

Win::HandleObj* Win::get_handle(uint32_t h, HandleKind expect) {
    if (h < 0x104u || (h & 3u) != 0) return nullptr;
    const size_t idx = (h - 0x100u) >> 2;
    if (idx == 0 || idx >= _handles.size() || _handles[idx].kind == HandleKind::kNone) return nullptr;
    if (expect != HandleKind::kNone && _handles[idx].kind != expect) return nullptr;
    return &_handles[idx];
}

bool Win::close_handle(uint32_t h) {
    HandleObj* o = get_handle(h);
    if (!o) return false;
    if ((o->kind == HandleKind::kFile || o->kind == HandleKind::kMapping || o->kind == HandleKind::kSocket) && o->fd >= 0) {
        ::close(o->fd);
    }
    if (o->kind == HandleKind::kMmio && o->mmio_owned) vm_free(o->aux0);
    *o = HandleObj{};
    return true;
}

void Win::push_msg(const WinMsg& m) {
    constexpr size_t kMaxMsgs = 4096u;
    if (_msg_queue.size() >= kMaxMsgs) {
        if (m.msg == 0x0012u /* WM_QUIT */) _msg_queue.back() = m;
        return;
    }
    _msg_queue.push_back(m);
}

uint8_t Win::emit_trap_bytes(uint8_t* p) const {
    if (_trap_mode == TrapMode::kVmcall) {
        p[0] = 0x0Fu; p[1] = 0x01u; p[2] = 0xC1u; // VMCALL (Intel VT-x)
        return 3u;
    }
    if (_trap_mode == TrapMode::kVmmcall) {
        p[0] = 0x0Fu; p[1] = 0x01u; p[2] = 0xD9u; // VMMCALL (AMD SVM)
        return 3u;
    }
    p[0] = 0xCDu; p[1] = 0x80u; // INT 0x80 (software VM & Ring-3 kVmCapUser32)
    return 2u;
}

uint16_t Win::alloc_teb_selector(uint32_t teb_va) {
    auto make_desc = [](uint32_t base, uint32_t limit20, uint16_t flags) -> uint64_t {
        return static_cast<uint64_t>(limit20 & 0xFFFFu) |
               (static_cast<uint64_t>(base & 0xFFFFFFu) << 16) |
               (static_cast<uint64_t>(flags & 0xFFu) << 40) |
               (static_cast<uint64_t>((limit20 >> 16) & 0xFu) << 48) |
               (static_cast<uint64_t>((flags >> 8) & 0xFu) << 52) |
               (static_cast<uint64_t>((base >> 24) & 0xFFu) << 56);
    };
    auto selector_in_use = [&](uint16_t sel) -> bool {
        for (const GuestThread& t : _threads) {
            if (t.alive && !t.exited && t.fs_sel == sel) return true;
        }
        return false;
    };
    if (_hw_user32) {
        for (uint32_t idx = 3u; idx < 259u; ++idx) {
            const uint16_t sel = static_cast<uint16_t>((idx << 3) | 7u);
            if (selector_in_use(sel)) continue;
            const uint64_t desc = make_desc(teb_va, 0x00000u, static_cast<uint16_t>(hw::kSegData32 | 0x60u));
            if (!_vm.set_ldt(idx, 1u, &desc)) return 0u;
            return sel;
        }
        return 0u;
    }
    if (_hw_vmx_svm) {
        for (uint32_t idx = 4u; idx < 128u; ++idx) {
            const uint16_t sel = static_cast<uint16_t>(idx << 3);
            if (selector_in_use(sel)) continue;
            const uint64_t desc = make_desc(teb_va, 0x00000u, hw::kSegData32);
            memcpy(_base + kGdtVa + idx * 8u, &desc, 8u);
            return sel;
        }
        return 0u;
    }
    return _fs_sel;
}

uint32_t Win::emit_thunk_stub(uint32_t id, uint8_t arg_count, bool is_cdecl) {
    if (_next_thunk_va + 16u > kThunkLimitVa) return 0;
    const uint32_t va = _next_thunk_va;
    _next_thunk_va += 16u;
    uint8_t* p = _base + va;
    // B8 <id:u32>   mov eax, id
    // [89 E1]       mov ecx, esp   (HW VT-x/SVM: passes guest ESP in r.rcx -> zero get_regs/set_regs!)
    // <trap>        int 0x80 / vmcall / vmmcall
    // C2 <n*4:u16>  ret n*4   (or C3 ret for cdecl / 0-arg)
    p[0] = 0xB8u;
    memcpy(p + 1, &id, 4u);
    uint8_t off = 5u;
    if (_hw_vmx_svm) {
        p[off++] = 0x89u;
        p[off++] = 0xE1u;
    }
    off = static_cast<uint8_t>(off + emit_trap_bytes(p + off));
    if (!is_cdecl && arg_count > 0) {
        const uint16_t pop = static_cast<uint16_t>(arg_count * 4u);
        p[off] = 0xC2u;
        memcpy(p + off + 1u, &pop, 2u);
        memset(p + off + 3u, 0x90, 16u - (off + 3u));
    } else {
        p[off] = 0xC3u;
        memset(p + off + 1u, 0x90, 16u - (off + 1u));
    }
    return va;
}

Win::ThunkMode Win::classify_thunk_mode(ApiFn fn) {
    if (fn == &Win::dx_did_enum_objects) return Win::ThunkMode::kFull;
    if (fn == &Win::k32_create_thread || fn == &Win::k32_exit_thread || fn == &Win::k32_load_library_a ||
        fn == &Win::u32_set_window_pos || fn == &Win::u32_set_focus || fn == &Win::u32_create_window_ex_a || fn == &Win::u32_create_window_ex_w || fn == &Win::u32_get_message_a ||
        fn == &Win::u32_dispatch_message_a || fn == &Win::u32_send_message_a || fn == &Win::u32_wait_message ||
        fn == &Win::u32_msg_wait_for_multiple || fn == &Win::u32_call_wndproc_a ||
        fn == &Win::u32_dialog_box_param_a || fn == &Win::u32_dialog_box_param_w || fn == &Win::u32_create_dialog_param_a || fn == &Win::u32_end_dialog ||
        fn == &Win::u32_def_dlg_proc_a || fn == &Win::u32_is_dialog_message_a ||
        fn == &Win::u32_set_dlg_item_text_a || fn == &Win::u32_get_dlg_item_text_a ||
        fn == &Win::u32_send_dlg_item_msg_a || fn == &Win::u32_message_box_a || fn == &Win::u32_message_box_w || fn == &Win::u32_message_box_ex_a ||
        fn == &Win::dx_dd_enum_display_modes || fn == &Win::dx_ddraw_enum_a || fn == &Win::dx_ddraw_enum_ex_a ||
        fn == &Win::dx_di_enum_devices || fn == &Win::dx_d3d7_enum_devices || fn == &Win::dx_d3d7_enum_zbuffer ||
        fn == &Win::legacy_enum || fn == &Win::d3d_dev_enum_tex_formats) {
        return Win::ThunkMode::kFull;
    }
    if (fn == &Win::k32_sleep || fn == &Win::k32_enter_cs || fn == &Win::k32_wait_single ||
        fn == &Win::k32_wait_multiple || fn == &Win::u32_peek_message_a) {
        return Win::ThunkMode::kFullIfMt;
    }
    return Win::ThunkMode::kFast;
}

uint32_t Win::register_api(const char* dll, const char* name, uint16_t ordinal, uint8_t arg_count, ApiFn fn, bool is_cdecl) {
    const uint32_t id = static_cast<uint32_t>(_thunks.size());
    const uint32_t stub = emit_thunk_stub(id, arg_count, is_cdecl);
    if (!stub) return 0;
    const std::string dl = to_lower(dll);
    _thunks.push_back({dl, name ? name : "", ordinal, arg_count, is_cdecl, classify_thunk_mode(fn), stub, fn});
    if (fn == &Win::k32_tls_alloc) _tls_alloc_id = id;
    else if (fn == &Win::k32_tls_free) _tls_free_id = id;
    if (name && *name) _api_by_name[dl + "!" + name] = stub;
    if (ordinal != 0) _api_by_ord[dl + "#" + std::to_string(ordinal)] = stub;
    return stub;
}

uint32_t Win::register_com_method(const char* label, uint8_t arg_count, ApiFn fn) {
    const uint32_t id = static_cast<uint32_t>(_thunks.size());
    const uint32_t stub = emit_thunk_stub(id, arg_count, false);
    if (!stub) return 0;
    _thunks.push_back({"com", label ? label : "", 0, arg_count, false, classify_thunk_mode(fn), stub, fn});
    return stub;
}

void Win::register_fast_stubs() {
    // Pure 32-bit in-guest machine-code fast-path stubs (0 VM exits, 0 JIT bailouts)
    static constexpr uint8_t kGetCurPidCode[] = {
        0x64, 0xA1, 0x20, 0x00, 0x00, 0x00, // mov eax, fs:[0x20] (TEB.ClientId.UniqueProcess)
        0xC3                                // ret
    };
    static constexpr uint8_t kSetLastErrorCode[] = {
        0x8B, 0x44, 0x24, 0x04,             // mov eax, [esp+4]
        0x64, 0xA3, 0x34, 0x00, 0x00, 0x00, // mov fs:[0x34], eax (TEB.LastErrorValue)
        0xC2, 0x04, 0x00                    // ret 4
    };
    static constexpr uint8_t kInterlockedXaddCode[] = {
        0x8B, 0x4C, 0x24, 0x04,             // mov ecx, [esp+4] (Addend)
        0x8B, 0x44, 0x24, 0x08,             // mov eax, [esp+8] (Value)
        0xF0, 0x0F, 0xC1, 0x01,             // lock xadd [ecx], eax -> eax = initial *Addend
        0xC2, 0x08, 0x00                    // ret 8
    };
    static constexpr uint8_t kInterlockedCmpxchgCode[] = {
        0x8B, 0x4C, 0x24, 0x04,             // mov ecx, [esp+4]  (Destination)
        0x8B, 0x54, 0x24, 0x08,             // mov edx, [esp+8]  (Exchange)
        0x8B, 0x44, 0x24, 0x0C,             // mov eax, [esp+12] (Comperand)
        0xF0, 0x0F, 0xB1, 0x11,             // lock cmpxchg [ecx], edx
        0xC2, 0x0C, 0x00                    // ret 12
    };
    (void)register_native_stub("kernel32.dll", "GetCurrentProcessId", kGetCurPidCode, sizeof(kGetCurPidCode));
    (void)register_native_stub("kernel32.dll", "SetLastError", kSetLastErrorCode, sizeof(kSetLastErrorCode));
    (void)register_native_stub("kernel32.dll", "InterlockedExchangeAdd", kInterlockedXaddCode, sizeof(kInterlockedXaddCode));
    (void)register_native_stub("kernel32.dll", "InterlockedCompareExchange", kInterlockedCmpxchgCode, sizeof(kInterlockedCmpxchgCode));

    // TlsGetValue fast path for index < 64: clear fs:[0x34], read fs:[0xE10 + idx*4]; jae fallback thunk on idx >= 64
    if (const auto it = _api_by_name.find("kernel32.dll!TlsGetValue"); it != _api_by_name.end()) {
        const uint32_t fallback_va = it->second;
        uint8_t code[] = {
            0x8B, 0x4C, 0x24, 0x04,                   // mov ecx, [esp+4]
            0x83, 0xF9, 0x40,                         // cmp ecx, 64
            0x0F, 0x83, 0x00, 0x00, 0x00, 0x00,       // jae fallback_va (rel32 at +9, next ip at +13)
            0x31, 0xC0,                               // xor eax, eax
            0x64, 0xA3, 0x34, 0x00, 0x00, 0x00,       // mov fs:[0x34], eax (clear LastError)
            0x64, 0x8B, 0x04, 0x8D, 0x10, 0x0E, 0x00, 0x00, // mov eax, fs:[ecx*4 + 0xE10]
            0xC2, 0x04, 0x00                          // ret 4
        };
        const uint32_t stub_va = (_next_thunk_va + 15u) & ~15u;
        if (stub_va + sizeof(code) <= kThunkLimitVa) {
            const int32_t rel = static_cast<int32_t>(fallback_va - (stub_va + 13u));
            memcpy(code + 9u, &rel, 4u);
            (void)register_native_stub("kernel32.dll", "TlsGetValue", code, sizeof(code));
        }
    }
    // TlsSetValue fast path for index < 64: write fs:[0xE10 + idx*4], return 1; jae fallback thunk on idx >= 64
    if (const auto it = _api_by_name.find("kernel32.dll!TlsSetValue"); it != _api_by_name.end()) {
        const uint32_t fallback_va = it->second;
        uint8_t code[] = {
            0x8B, 0x4C, 0x24, 0x04,                   // mov ecx, [esp+4]
            0x83, 0xF9, 0x40,                         // cmp ecx, 64
            0x0F, 0x83, 0x00, 0x00, 0x00, 0x00,       // jae fallback_va (rel32 at +9, next ip at +13)
            0x8B, 0x44, 0x24, 0x08,                   // mov eax, [esp+8]
            0x64, 0x89, 0x04, 0x8D, 0x10, 0x0E, 0x00, 0x00, // mov fs:[ecx*4 + 0xE10], eax
            0xB8, 0x01, 0x00, 0x00, 0x00,             // mov eax, 1
            0xC2, 0x08, 0x00                          // ret 8
        };
        const uint32_t stub_va = (_next_thunk_va + 15u) & ~15u;
        if (stub_va + sizeof(code) <= kThunkLimitVa) {
            const int32_t rel = static_cast<int32_t>(fallback_va - (stub_va + 13u));
            memcpy(code + 9u, &rel, 4u);
            (void)register_native_stub("kernel32.dll", "TlsSetValue", code, sizeof(code));
        }
    }
}

void Win::sync_tls_teb(uint32_t id, uint32_t ret, uint32_t arg0) {
    uint32_t idx = ~0u;
    if (id == _tls_alloc_id && ret < 64u) idx = ret;
    else if (id == _tls_free_id && ret != 0u && arg0 < 64u) idx = arg0;
    if (idx >= 64u) return;
    if (_threads.empty()) {
        wr32(kTebVa + 0xE10u + idx * 4u, 0u);
    } else {
        for (const GuestThread& t : _threads) {
            if (t.teb_va) wr32(t.teb_va + 0xE10u + idx * 4u, 0u);
        }
    }
}

uint32_t Win::alloc_com_vtable(const std::vector<uint32_t>& method_stubs) {
    const uint32_t bytes = static_cast<uint32_t>(method_stubs.size() * 4u);
    if (_next_com_va + bytes > kComVtableLim) return 0;
    const uint32_t va = _next_com_va;
    _next_com_va += (bytes + 15u) & ~15u;
    for (size_t i = 0; i < method_stubs.size(); ++i) wr32(va + static_cast<uint32_t>(i * 4u), method_stubs[i]);
    return va;
}

uint32_t Win::resolve_api(const std::string& dll_lower, const std::string& name, uint16_t ordinal, bool allow_stub) {
    if (!name.empty()) {
        const auto it = _api_by_name.find(dll_lower + "!" + name);
        if (it != _api_by_name.end()) return it->second;
    }
    if (ordinal != 0) {
        const auto it = _api_by_ord.find(dll_lower + "#" + std::to_string(ordinal));
        if (it != _api_by_ord.end()) return it->second;
    }
    if (!allow_stub) return 0;
    // Generate a logged fallback stub (0-pop cdecl safe fallback; prints first call for quick bring-up diagnostics)
    const std::string label = name.empty() ? ("#" + std::to_string(ordinal)) : name;
    return register_api(dll_lower.c_str(), name.empty() ? nullptr : name.c_str(), ordinal, 0, &Win::api_unimplemented, true);
}

uint32_t Win::api_unimplemented(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t id = static_cast<uint32_t>(regs.rax);
    if (id < _thunks.size()) {
        fprintf(stderr, "vrtl[win]: stub %s!%s (ord %u) -> 0\n",
                _thunks[id].dll.c_str(), _thunks[id].name.c_str(), static_cast<unsigned>(_thunks[id].ordinal));
    }
    return 0;
}

void Win::invoke_callback(abi::x86::VmRegs& regs, uint32_t fn_va, const uint32_t* args, uint32_t n_args, bool preserve_eax) {
    if (!fn_va || _cb_frames.size() >= 256u) return;
    const uint32_t sp_cur = static_cast<uint32_t>(regs.rsp);
    const uint32_t need = (n_args + 1u) * 4u;
    if (sp_cur < need || !gptr(sp_cur - need, need)) return;
    _cb_frames.push_back({0, static_cast<uint32_t>(regs.rip), sp_cur, static_cast<uint32_t>(regs.rax), preserve_eax,
                          fn_va,
                          n_args > 0 ? args[0] : 0u,
                          n_args > 1 ? args[1] : 0u,
                          n_args > 2 ? args[2] : 0u,
                          n_args > 3 ? args[3] : 0u});
    uint32_t sp = sp_cur;
    for (uint32_t i = n_args; i-- > 0;) {
        sp -= 4u;
        wr32(sp, args[i]);
    }
    sp -= 4u;
    wr32(sp, _cb_ret_stub_va);
    regs.rsp = sp;
    regs.rip = fn_va;
}

uint32_t Win::tick_ms() const {
    return static_cast<uint32_t>((monotonic_ns() - _start_ns) / 1'000'000ull);
}

uint64_t Win::qpc_now() const {
    return (monotonic_ns() - _start_ns) / 1000ull; // 1 MHz monotonic ticks
}

void Win::set_last_error(uint32_t err) {
    _last_error = err;
    const uint32_t teb = (_cur_thread < _threads.size() && _threads[_cur_thread].teb_va) ? _threads[_cur_thread].teb_va : kTebVa;
    wr32(teb + 0x34u, err); // TEB.LastErrorValue
}

uint32_t Win::last_error() const {
    if (!_base) return _last_error;
    const uint32_t teb = (_cur_thread < _threads.size() && _threads[_cur_thread].teb_va) ? _threads[_cur_thread].teb_va : kTebVa;
    return rd32(teb + 0x34u);
}

bool Win::user_segment(uint16_t sel, abi::x86::VmSeg& out) const {
    if (_win16 && win16_lookup_seg(sel, out)) return true;
    const uint16_t idx = sel & 0xFFFCu;
    if (_cur_thread < _threads.size() && idx == (_threads[_cur_thread].fs_sel & 0xFFFCu)) {
        const uint32_t teb = _threads[_cur_thread].teb_va ? _threads[_cur_thread].teb_va : kTebVa;
        out = abi::x86::VmSeg{sel, _fs_attrib, 0x00000FFFu, teb};
        return true;
    }
    for (const GuestThread& t : _threads) {
        if (t.alive && !t.exited && t.teb_va && idx == (t.fs_sel & 0xFFFCu)) {
            out = abi::x86::VmSeg{sel, _fs_attrib, 0x00000FFFu, t.teb_va};
            return true;
        }
    }
    if (idx == (_fs_sel & 0xFFFCu)) {
        const uint32_t teb = (_cur_thread < _threads.size() && _threads[_cur_thread].teb_va) ? _threads[_cur_thread].teb_va : kTebVa;
        out = abi::x86::VmSeg{sel, _fs_attrib, 0x00000FFFu, teb};
        return true;
    }
    const uint16_t dpl = _hw_user32 ? 0x60u : 0u;
    if (idx == (_ds_sel & 0xFFFCu) || idx == 0u) {
        out = abi::x86::VmSeg{sel, static_cast<uint16_t>(hw::kSegData32 | dpl), 0xFFFFFFFFu, 0};
        return true;
    }
    if (idx == (_cs_sel & 0xFFFCu)) {
        out = abi::x86::VmSeg{sel, static_cast<uint16_t>(hw::kSegCode32 | dpl), 0xFFFFFFFFu, 0};
        return true;
    }
    return false;
}

bool Win::start(Machine& machine, const char* path, int argc, char* const* argv) {
    _base = _vm.ram_at(0, _vm.ram_size());
    _arena_size = _vm.ram_size();
    if (!_base || _arena_size < (16u << 20)) {
        fprintf(stderr, "vrtl[win]: need at least 16 MiB RAM arena\n");
        return false;
    }
    memset(_base, 0, kExeDefaultVa); // Zero system area [0..4 MiB]; higher arena pages are zero-filled on demand / vm_alloc
    _start_ns = monotonic_ns();
    const char* tr = ::getenv("VRTL_WIN_TRACE");
    _trace = (tr && tr[0] >= '1' && tr[0] <= '9') ? static_cast<uint8_t>(tr[0] - '0') : 0u;
    _exe_path = path;
    if (!_exe_path.empty() && _exe_path[0] != '/') {
        char cwd_buf[512]{};
        if (::getcwd(cwd_buf, sizeof(cwd_buf))) {
            std::string base(cwd_buf);
            if (!base.empty() && base.back() != '/') base.push_back('/');
            if (_exe_path.size() >= 2u && _exe_path[0] == '.' && _exe_path[1] == '/') _exe_path = base + _exe_path.substr(2u);
            else _exe_path = base + _exe_path;
        }
    }
    const size_t slash = _exe_path.find_last_of('/');
    _exe_dir = slash == std::string::npos ? "." : (slash == 0 ? "/" : _exe_path.substr(0, slash));
    if (_exe_dir_fd >= 0) { ::close(_exe_dir_fd); _exe_dir_fd = -1; }
    _exe_dir_fd = ::open(_exe_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    // Default drive C: to the current working directory (matching DOS) so launching an installer
    // from a read-only --cdrom D: mount still has a writable C:\ install target.
    auto matches_prefix = [](const std::string& p, const std::string& root) -> bool {
        if (root.empty()) return false;
        if (root == "/") return !p.empty() && p[0] == '/';
        return p.size() >= root.size() && p.compare(0, root.size(), root) == 0 &&
               (p.size() == root.size() || p[root.size()] == '/');
    };
    if (_drives['C' - 'A'].host_dir.empty()) {
        bool on_other_drive = false;
        for (int d = 0; d < 26; ++d) {
            if (d != 'C' - 'A' && matches_prefix(_exe_dir, _drives[d].host_dir)) {
                on_other_drive = true;
                break;
            }
        }
        char cwd_buf[512]{};
        const std::string host_cwd = ::getcwd(cwd_buf, sizeof(cwd_buf)) ? std::string(cwd_buf) : std::string(".");
        struct stat est{};
        const bool exe_dir_ro = (::stat(_exe_dir.c_str(), &est) == 0 && (est.st_mode & 0222u) == 0u);
        if (exe_dir_ro && !on_other_drive && _drives['D' - 'A'].host_dir.empty()) {
            add_drive('D', _exe_dir.c_str(), true);
            on_other_drive = true;
        }
        if (on_other_drive || matches_prefix(_exe_dir, host_cwd)) {
            add_drive('C', host_cwd.c_str(), false);
        } else {
            add_drive('C', _exe_dir.c_str(), false);
        }
    }

    // Initialize guest Windows CWD from longest matching mapped drive (preferring non-C: on tie)
    _cur_drive = 'C';
    _win_cwd = "C:\\";
    _cwd = !_drives['C' - 'A'].host_dir.empty() ? _drives['C' - 'A'].host_dir : _exe_dir;
    int best_d = -1;
    size_t best_len = 0;
    for (int d = 0; d < 26; ++d) {
        const std::string& hd = _drives[d].host_dir;
        if (!matches_prefix(_exe_dir, hd)) continue;
        if (best_d < 0 || hd.size() > best_len || (hd.size() == best_len && d != 'C' - 'A')) {
            best_d = d;
            best_len = hd.size();
        }
    }
    if (best_d >= 0) {
        const std::string& hd = _drives[best_d].host_dir;
        _cur_drive = static_cast<char>('A' + best_d);
        std::string rel = (hd == "/") ? _exe_dir : _exe_dir.substr(hd.size());
        for (char& c : rel) if (c == '/') c = '\\';
        if (rel.empty() || rel[0] != '\\') rel.insert(rel.begin(), '\\');
        _win_cwd.clear();
        _win_cwd.push_back(_cur_drive);
        _win_cwd.push_back(':');
        _win_cwd += rel;
        _cwd = _exe_dir;
    }

    // Select execution mode: native hardware VT-x/SVM, native Ring-3 kVmCapUser32, or software VM
    _hw_user32 = !_vm.software() && _vm.caps().backend == abi::kVmBackendVm86;
    _hw_vmx_svm = !_vm.software() && (_vm.caps().backend == abi::kVmBackendIntelVtx ||
                                      _vm.caps().backend == abi::kVmBackendAmdSvm);
    if (_hw_vmx_svm) {
        _trap_mode = (_vm.caps().backend == abi::kVmBackendIntelVtx) ? TrapMode::kVmcall : TrapMode::kVmmcall;
        _cs_sel = 0x08u;
        _ds_sel = 0x10u;
        _fs_sel = 0x20u;
        _fs_attrib = hw::kSegData32;
    } else if (_hw_user32) {
        _trap_mode = TrapMode::kInt80;
        _cs_sel = 0x0Fu; // LDT idx 1, TI=1, RPL=3
        _ds_sel = 0x17u; // LDT idx 2, TI=1, RPL=3
        _fs_sel = 0x1Fu; // LDT idx 3, TI=1, RPL=3
        _fs_attrib = static_cast<uint16_t>(hw::kSegData32 | 0x60u);
    } else {
        _trap_mode = TrapMode::kInt80;
        _cs_sel = kCsSel;
        _ds_sel = kDsSel;
        _fs_sel = kFsSel;
        _fs_attrib = hw::kSegData32;
    }

    if (_trace) {
        fprintf(stderr, "vrtl[win]: mode=%s backend=%s\n",
                _hw_vmx_svm ? "hw-vm" : (_hw_user32 ? "hw-user32" : "software"),
                abi::vm_backend_name(_vm.caps().backend));
    }

    if (is_ne16(_exe_path.c_str())) {
        return start_win16(machine, path, argc, argv);
    }

    // Emit callback return sentinel stub:
    //   89 C1              mov ecx, eax    (preserve callback return value in ECX)
    //   B8 FF FF FF 00     mov eax, kApiCallbackReturn
    //   <trap>             int 0x80 / vmcall / vmmcall
    _cb_ret_stub_va = _next_thunk_va;
    _next_thunk_va += 16u;
    {
        uint8_t* p = _base + _cb_ret_stub_va;
        p[0] = 0x89u; p[1] = 0xC1u;
        p[2] = 0xB8u;
        const uint32_t id = kApiCallbackReturn;
        memcpy(p + 3, &id, 4u);
        (void)emit_trap_bytes(p + 7u);
    }

    // Emit thread exit return sentinel stub (when ThreadProc returns, ECX=exitcode, EAX=kApiThreadExit):
    _thread_exit_stub_va = _next_thunk_va;
    _next_thunk_va += 16u;
    {
        uint8_t* p = _base + _thread_exit_stub_va;
        p[0] = 0x89u; p[1] = 0xC1u;
        p[2] = 0xB8u;
        const uint32_t id = kApiThreadExit;
        memcpy(p + 3, &id, 4u);
        (void)emit_trap_bytes(p + 7u);
    }

    // Emit modal dialog pump loop stub: mov eax, kApiDialogLoop; <trap>; jmp back to p[0]
    _dlg_loop_stub_va = _next_thunk_va;
    _next_thunk_va += 16u;
    {
        uint8_t* p = _base + _dlg_loop_stub_va;
        p[0] = 0xB8u;
        const uint32_t id = kApiDialogLoop;
        memcpy(p + 1, &id, 4u);
        const uint8_t tlen = emit_trap_bytes(p + 5u);
        const uint8_t joff = static_cast<uint8_t>(5u + tlen);
        p[joff] = 0xEBu;
        p[joff + 1u] = static_cast<uint8_t>(-(static_cast<int>(joff) + 2));
    }

    // Initialize default 256-entry GDI grayscale palette
    for (uint32_t i = 0; i < 256u; ++i) _gdi_palette[i] = (i << 16) | (i << 8) | i;

    // Seed standard Windows 98 registry keys (Shell Folders, Program Files, DirectX)
    auto set_reg_sz = [&](const char* key, const char* val, const char* str) {
        RegValue rv;
        rv.type = 1u; // REG_SZ
        const size_t n = strlen(str) + 1u;
        rv.data.assign(reinterpret_cast<const uint8_t*>(str), reinterpret_cast<const uint8_t*>(str) + n);
        _registry[to_lower(key)][to_lower(val)] = std::move(rv);
    };
    set_reg_sz("HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders", "Programs", "C:\\Windows\\Start Menu\\Programs");
    set_reg_sz("HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders", "Start Menu", "C:\\Windows\\Start Menu");
    set_reg_sz("HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders", "Desktop", "C:\\Windows\\Desktop");
    set_reg_sz("HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders", "Personal", "C:\\My Documents");
    set_reg_sz("HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders", "Common Programs", "C:\\Windows\\Start Menu\\Programs");
    set_reg_sz("HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders", "Common Start Menu", "C:\\Windows\\Start Menu");
    set_reg_sz("HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders", "Common Desktop", "C:\\Windows\\Desktop");
    set_reg_sz("HKLM\\Software\\Microsoft\\Windows\\CurrentVersion", "ProgramFilesDir", "C:\\Program Files");
    set_reg_sz("HKLM\\Software\\Microsoft\\Windows\\CurrentVersion", "CommonFilesDir", "C:\\Program Files\\Common Files");
    set_reg_sz("HKLM\\Software\\Microsoft\\Windows\\CurrentVersion", "SystemRoot", "C:\\Windows");
    set_reg_sz("HKLM\\Software\\Microsoft\\DirectX", "Version", "4.06.02.0436");
    load_registry();

    // Build command line and environment block in kProcDataVa
    std::string exe_base_name = slash == std::string::npos ? _exe_path : _exe_path.substr(slash + 1u);
    std::string cmdline = module_path(_exe_path, exe_base_name);
    if (cmdline.find(' ') != std::string::npos) cmdline = "\"" + cmdline + "\"";
    for (int i = 1; i < argc; ++i) {
        cmdline.push_back(' ');
        if (argv[i]) cmdline += argv[i];
    }
    _cmdline_va = kProcDataVa;
    write_cstr(_cmdline_va, 2048u, cmdline);
    write_wstr_ascii(_cmdline_va + 2048u, 1024u, cmdline);

    _env_va = kProcDataVa + 0x1000u;
    const char* env_init = "PATH=C:\\WINDOWS;C:\\WINDOWS\\SYSTEM\0WINDIR=C:\\WINDOWS\0TEMP=C:\\TEMP\0\0";
    memcpy(_base + _env_va, env_init, 67u);

    // Initialize TEB (0x00010000) & PEB (0x00011000)
    wr32(kTebVa + 0x00u, 0xFFFFFFFFu); // ExceptionList (SEH end)
    wr32(kTebVa + 0x04u, kStackTopVa); // StackBase
    wr32(kTebVa + 0x08u, kStackBaseVa);// StackLimit
    wr32(kTebVa + 0x18u, kTebVa);      // NtTib.Self
    wr32(kTebVa + 0x20u, 1000u);       // ClientId.UniqueProcess
    wr32(kTebVa + 0x24u, 1001u);       // ClientId.UniqueThread
    wr32(kTebVa + 0x30u, kPebVa);      // ProcessEnvironmentBlock
    wr32(kTebVa + 0x34u, 0u);          // LastErrorValue
    wr32(kPebVa + 0x18u, 0x00010001u); // ProcessHeap

    // Reserve built-in system DLLs as virtual modules
    static constexpr const char* kBuiltins[] = {
        "kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll",
        "winmm.dll", "wsock32.dll", "ws2_32.dll", "ddraw.dll",
        "dsound.dll", "dinput.dll", "opengl32.dll", "glu32.dll", "ole32.dll", "shell32.dll", "version.dll",
        "comctl32.dll", "comdlg32.dll", "winspool.drv", "crtdll.dll", "msvcrt.dll",
    };
    uint32_t fake_base = 0x70000000u;
    for (const char* b : kBuiltins) {
        if (strcmp(b, "msvcrt.dll") == 0) {
            const char* native = ::getenv("VRTL_WIN_NATIVE_CRT");
            if (native && strcmp(native, "1") == 0) continue;
        }
        Module m;
        m.name = b;
        m.base = fake_base;
        m.image_size = 0x10000u;
        m.builtin = true;
        m.dll_main_done = true;
        _modules.push_back(std::move(m));
        fake_base += 0x00100000u;
    }

    // Register all built-in Win32 & DirectX APIs
    register_kernel32();
    register_advapi32();
    register_user32();
    register_gdi32();
    register_winmm();
    register_wsock32();
    register_dx();
    register_gl();
    register_d3d();
    register_compat();
    register_dialogs();
    register_fast_stubs();

    // Load the main PE32 executable (and any guest DLLs it imports, e.g. Storm.dll)
    _gl_title = exe_base_name;
    std::vector<uint32_t> init_dlls;
    _main_hmodule = load_pe_module(_exe_path, to_lower(exe_base_name), true, &init_dlls);
    if (!_main_hmodule) {
        fprintf(stderr, "vrtl[win]: failed to load PE32 image %s\n", path);
        return false;
    }
    wr32(kPebVa + 0x08u, _main_hmodule); // PEB.ImageBaseAddress

    Module* main_mod = find_module_by_handle(_main_hmodule);
    if (!main_mod || !main_mod->entry_va) {
        fprintf(stderr, "vrtl[win]: %s has no entry point\n", path);
        return false;
    }

    // Set initial 32-bit x86 protected-mode CPU state with FS -> TEB
    abi::x86::VmRegs r{};
    r.rip = main_mod->entry_va;
    // Supply a terminal caller for programs that walk EBP until they
    // see a system return address. Page zero is mapped in the guest.
    r.rsp = kStackTopVa - 16u;
    r.rbp = r.rsp;
    wr32(kStackTopVa - 16u, 0u);
    wr32(kStackTopVa - 12u, 0xFFFFFFFFu);
    if (_hw_vmx_svm) {
        // Populate 32-bit GDT at kGdtVa and 4 MiB PSE identity Page Directory at kPdVa
        auto* gdt = reinterpret_cast<uint64_t*>(_base + kGdtVa);
        gdt[0] = 0;
        gdt[1] = 0x00CF9B000000FFFFull; // 0x08: 32-bit Ring-0 flat code
        gdt[2] = 0x00CF93000000FFFFull; // 0x10: 32-bit Ring-0 flat data
        gdt[3] = 0x00008B0000000067ull; // 0x18: 32-bit busy TSS
        const uint16_t main_fs = alloc_teb_selector(kTebVa);
        if (!main_fs) return false;
        for (uint32_t i = 0; i < 1024u; ++i) wr32(kPdVa + i * 4u, (i << 22) | 0x87u);
        r.rflags = hw::kEflagsFixed;
        r.cr0 = hw::kCr0Pe | hw::kCr0Et | hw::kCr0Ne | hw::kCr0Pg;
        r.cr3 = kPdVa;
        r.cr4 = hw::kCr4Pse | hw::kCr4Osfxsr | hw::kCr4Osxmmexcpt;
        r.cs = {_cs_sel, hw::kSegCode32, 0xFFFFFFFFu, 0};
        r.ds = r.es = r.ss = r.gs = {_ds_sel, hw::kSegData32, 0xFFFFFFFFu, 0};
        r.fs = {main_fs, _fs_attrib, 0x00000FFFu, kTebVa};
        r.ldtr = {0, hw::kSegLdt, 0xFFFFu, 0};
        r.tr = {0x18u, hw::kSegTss32, 0x0067u, 0};
        r.gdtr = {0, 0, 0x03FFu, kGdtVa};
    } else if (_hw_user32) {
        // Install Ring-3 flat LDT descriptors (idx 1 = CS 0x0F, idx 2 = DS/ES/SS 0x17, idx 3 = FS TEB 0x1F)
        const uint64_t ldt_cd[2] = {
            0x00CFFB000000FFFFull, // idx 1: 32-bit Ring-3 flat code
            0x00CFF3000000FFFFull, // idx 2: 32-bit Ring-3 flat data
        };
        if (!_vm.set_ldt(1u, 2u, ldt_cd)) {
            fprintf(stderr, "vrtl[win]: failed to install Ring-3 LDT descriptors\n");
            return false;
        }
        const uint16_t main_fs = alloc_teb_selector(kTebVa);
        if (!main_fs) return false;
        r.rflags = hw::kEflagsFixed | hw::kEflagsIf;
        r.cr0 = hw::kCr0Pe | hw::kCr0Et | hw::kCr0Ne;
        r.cs = {_cs_sel, static_cast<uint16_t>(hw::kSegCode32 | 0x60u), 0xFFFFFFFFu, 0};
        r.ds = r.es = r.ss = {_ds_sel, static_cast<uint16_t>(hw::kSegData32 | 0x60u), 0xFFFFFFFFu, 0};
        r.fs = {main_fs, _fs_attrib, 0x00000FFFu, kTebVa};
        r.gs = {0, 0, 0, 0};
    } else {
        r.rflags = hw::kEflagsFixed | hw::kEflagsIf;
        r.cr0 = hw::kCr0Pe | hw::kCr0Et | hw::kCr0Ne;
        r.cr4 = hw::kCr4Osfxsr | hw::kCr4Osxmmexcpt;
        r.cs = {_cs_sel, hw::kSegCode32, 0xFFFFFFFFu, 0};
        r.ds = r.es = r.ss = r.gs = {_ds_sel, hw::kSegData32, 0xFFFFFFFFu, 0};
        r.fs = {_fs_sel, _fs_attrib, 0x00000FFFu, kTebVa};
    }

    // Chain guest DLL DllMain(hMod, DLL_PROCESS_ATTACH=1, lpvReserved=1 for static load) ahead of EXE entry!
    for (size_t i = init_dlls.size(); i-- > 0;) {
        Module* dm = find_module_by_handle(init_dlls[i]);
        if (dm && dm->entry_va && !dm->dll_main_done) {
            dm->dll_main_done = true;
            const uint32_t args[3] = {dm->base, 1u /* DLL_PROCESS_ATTACH */, 1u /* static load */};
            invoke_callback(r, dm->entry_va, args, 3u, true);
        }
    }

    // Initialize main guest thread (index 0)
    _threads.clear();
    {
        GuestThread main_t;
        main_t.tid = 1001u;
        main_t.stack_base = kStackBaseVa;
        main_t.stack_size = kStackTopVa - kStackBaseVa;
        main_t.teb_va = kTebVa;
        main_t.fs_sel = r.fs.selector;
        main_t.regs = r;
        main_t.alive = true;
        _threads.push_back(std::move(main_t));
        _cur_thread = 0;
    }

    if (_allow_window && Window::possible(_vm.ring())) {
        _window = std::make_unique<Window>(_vm.ring(), exe_base_name.c_str());
    }
    if (_allow_sound && SoundOut::available()) {
        _sound = std::make_unique<SoundOut>(_audio_ring);
    }

    return machine.cpu(0).set_regs(r);
}

bool Win::yield_thread(Machine& machine, abi::x86::VmRegs& regs, bool force) {
    if (_threads.size() <= 1u) return false;
    auto is_runnable = [&](GuestThread& t, uint64_t now, bool is_cur) -> bool {
        if (!t.alive || t.exited || t.suspend_count > 0u) return false;
        if (t.sleep_until_ns) {
            if (now < t.sleep_until_ns) return false;
            t.sleep_until_ns = 0;
        }
        if (t.wait_cs) {
            const uint32_t owner = rd32(t.wait_cs + 12u);
            if (owner != 0u && owner != t.tid) return false;
            wr32(t.wait_cs + 12u, t.tid);
            wr32(t.wait_cs + 8u, rd32(t.wait_cs + 8u) + 1u);
            t.wait_cs = 0u;
        }
        auto handle_ready = [&](uint32_t hv) -> bool {
            HandleObj* h = get_handle(hv);
            if (!h) return true;
            if (h->kind == HandleKind::kThread) {
                const size_t ti = h->aux0;
                return !(ti < _threads.size() && !_threads[ti].exited);
            }
            if (h->kind == HandleKind::kEvent) return h->flag1;
            if (h->kind == HandleKind::kSemaphore) return h->aux0 > 0u;
            return true;
        };
        auto consume_handle = [&](uint32_t hv) {
            if (HandleObj* h = get_handle(hv)) {
                if (h->kind == HandleKind::kEvent && !h->flag0) h->flag1 = false;
                else if (h->kind == HandleKind::kSemaphore && h->aux0 > 0u) --h->aux0;
            }
        };
        if (!t.wait_handles.empty()) {
            if (t.wait_all) {
                bool all_ready = true;
                for (uint32_t hv : t.wait_handles) {
                    if (!handle_ready(hv)) { all_ready = false; break; }
                }
                if (all_ready) {
                    for (uint32_t hv : t.wait_handles) consume_handle(hv);
                    t.wait_handles.clear();
                    t.wait_all = false;
                    t.wait_deadline_ns = 0;
                    (is_cur ? regs.rax : t.regs.rax) = 0u;
                    return true;
                }
            } else {
                for (size_t wi = 0; wi < t.wait_handles.size(); ++wi) {
                    if (handle_ready(t.wait_handles[wi])) {
                        consume_handle(t.wait_handles[wi]);
                        t.wait_handles.clear();
                        t.wait_all = false;
                        t.wait_deadline_ns = 0;
                        (is_cur ? regs.rax : t.regs.rax) = static_cast<uint32_t>(wi);
                        return true;
                    }
                }
            }
            if (t.wait_deadline_ns && now >= t.wait_deadline_ns) {
                t.wait_handles.clear();
                t.wait_all = false;
                t.wait_deadline_ns = 0;
                (is_cur ? regs.rax : t.regs.rax) = 0x00000102u; // WAIT_TIMEOUT
                return true;
            }
            return false;
        }
        if (t.wait_handle) {
            if (handle_ready(t.wait_handle)) {
                consume_handle(t.wait_handle);
                t.wait_handle = 0;
                t.wait_deadline_ns = 0;
                return true;
            }
            if (t.wait_deadline_ns && now >= t.wait_deadline_ns) {
                t.wait_handle = 0;
                t.wait_deadline_ns = 0;
                (is_cur ? regs.rax : t.regs.rax) = 0x00000102u; // WAIT_TIMEOUT
                return true;
            }
            return false;
        }
        return true;
    };

    const size_t n = _threads.size();
    auto pick_next = [&](uint64_t now) -> size_t {
        for (size_t step = 1; step <= n; ++step) {
            const size_t cand = (_cur_thread + step) % n;
            if (cand == _cur_thread && !force) break;
            if (is_runnable(_threads[cand], now, cand == _cur_thread)) return cand;
        }
        return n;
    };

    size_t next = pick_next(qpc_now() * 1000ull);
    while (next == n && force && !machine.stopped() && !_quit_posted) {
        uint64_t earliest_ns = ~0ull;
        for (size_t i = 0; i < n; ++i) {
            const GuestThread& t = _threads[i];
            if (!t.alive || t.exited || t.suspend_count > 0u) continue;
            if (t.sleep_until_ns && t.sleep_until_ns < earliest_ns) earliest_ns = t.sleep_until_ns;
            if (t.wait_deadline_ns && t.wait_deadline_ns < earliest_ns) earliest_ns = t.wait_deadline_ns;
        }
        if (earliest_ns == ~0ull) break; // all threads exited or permanently blocked
        const uint64_t now = qpc_now() * 1000ull;
        uint64_t wait_ns = earliest_ns > now ? (earliest_ns - now) : 0ull;
        if (wait_ns > 5'000'000ull) wait_ns = 5'000'000ull;
        if (wait_ns > 0ull) {
            timespec ts{0, static_cast<long>(wait_ns)};
            nanosleep(&ts, nullptr);
        }
        pump_window_events();
        mix_dsound_audio();
        next = pick_next(qpc_now() * 1000ull);
    }
    if (next == n) {
        // No thread can run (deadlock or shutdown): clear any pending wait on current thread and report WAIT_TIMEOUT
        // instead of leaving stale wait state or falsely returning WAIT_OBJECT_0.
        GuestThread& cur = _threads[_cur_thread];
        if (cur.wait_handle || !cur.wait_handles.empty()) {
            cur.wait_handle = 0;
            cur.wait_handles.clear();
            cur.wait_all = false;
            cur.wait_deadline_ns = 0;
            regs.rax = 0x00000102u; // WAIT_TIMEOUT
        }
        cur.wait_cs = 0;
        cur.sleep_until_ns = 0;
        return false;
    }
    if (next == _cur_thread) {
        return false;
    }

    // Save current thread state
    GuestThread& cur = _threads[_cur_thread];
    cur.regs = regs;
    cur.cb_frames = std::move(_cb_frames);
    cur.tls_vals = std::move(_tls_vals);
    cur.last_error = cur.teb_va ? rd32(cur.teb_va + 0x34u) : _last_error;

    // Switch to next thread
    _cur_thread = next;
    GuestThread& nxt = _threads[_cur_thread];
    regs = nxt.regs;
    regs.fs = {nxt.fs_sel, _fs_attrib, 0x00000FFFu, nxt.teb_va};
    _cb_frames = std::move(nxt.cb_frames);
    _tls_vals = std::move(nxt.tls_vals);
    _last_error = nxt.teb_va ? rd32(nxt.teb_va + 0x34u) : nxt.last_error;
    return true;
}

void Win::exit_current_thread(Machine& machine, abi::x86::VmRegs& regs, uint32_t code) {
    if (_cur_thread < _threads.size()) {
        _threads[_cur_thread].alive = false;
        _threads[_cur_thread].exited = true;
        _threads[_cur_thread].exit_code = code;
    }
    if (!yield_thread(machine, regs, true)) {
        _exit_code = static_cast<int>(code);
        machine.stop(Machine::Stop::kPowerOff);
    }
}

// First-chance x86 SEH for invalid instructions and access faults. The registration record is
// linked from FS:[0]. Put EXCEPTION_RECORD and CONTEXT on the guest stack.
bool Win::user_exception(abi::x86::VmRegs& r, uint32_t code, uint32_t address, bool is_write) {
    const uint32_t frame = rd32(static_cast<uint32_t>(r.fs.base));
    if (!_cb_frames.empty() && _cb_frames.back().exception_context && _cb_frames.back().arg1 == frame && _cb_frames.back().saved_rip == r.rip) {
        return false;
    }
    if (!frame || frame == 0xffffffffu || !gptr(frame, 8) || r.rsp < 1024 || _cb_frames.size() >= 256) return false;
    const uint32_t handler = rd32(frame + 4);
    const uint32_t record = (static_cast<uint32_t>(r.rsp) - 896) & ~15u;
    if (!handler || !gptr(handler, 1) || !gptr(record - 20, 916)) return false;
    memset(gptr(record, 896), 0, 896);
    wr32(record, code);
    if (code == 0xc0000005u) {
        wr32(record + 16, 2);
        wr32(record + 20, is_write ? 1u : 0u);
        wr32(record + 24, address);
    }
    wr32(record + 12, r.rip);
    const uint32_t c = record + 80;
    wr32(c, 0x10007);
    const uint64_t fields[] = {r.gs.selector, r.fs.selector, r.es.selector, r.ds.selector,
        r.rdi, r.rsi, r.rbx, r.rdx, r.rcx, r.rax, r.rbp, r.rip, r.cs.selector, r.rflags, r.rsp, r.ss.selector};
    for (unsigned i = 0; i < 16; ++i) wr32(c + 140 + 4 * i, static_cast<uint32_t>(fields[i]));
    const uint32_t args[] = {record, frame, c, 0};
    r.rflags &= ~0x400ull; // Clear DF on SEH handler entry per x86 ABI.
    r.rsp = record;
    invoke_callback(r, handler, args, 4, false);
    _cb_frames.back().exception_context = c;
    return true;
}

bool Win::user_syscall(Machine& machine, abi::x86::VmRegs& regs, bool /*mode64*/) {
    const uint32_t id = static_cast<uint32_t>(regs.rax);
    if (id == kApiWin16CbReturn) {
        return win16_callback_return(machine, regs);
    }
    if (id >= kApiWin16Base && id < kApiWin16Base + 0x10000u) {
        return win16_dispatch(machine, regs, id - kApiWin16Base);
    }
    if (id == kApiCallbackReturn) {
        // Discard SEH frames that unwound out of their handler via longjmp/RtlUnwind.
        while (!_cb_frames.empty() && _cb_frames.back().exception_context &&
               _cb_frames.back().exception_context < static_cast<uint32_t>(regs.rsp)) {
            _cb_frames.pop_back();
        }
        if (_cb_frames.empty()) {
            machine.stop(Machine::Stop::kPowerOff);
            return false;
        }
        if (const uint32_t c = _cb_frames.back().exception_context) {
            const CallbackFrame f = _cb_frames.back();
            _cb_frames.pop_back();
            const uint32_t disp = static_cast<uint32_t>(regs.rcx);
            if (disp == 0u) { // ExceptionContinueExecution
                regs.rdi = rd32(c + 156); regs.rsi = rd32(c + 160); regs.rbx = rd32(c + 164);
                regs.rdx = rd32(c + 168); regs.rcx = rd32(c + 172); regs.rax = rd32(c + 176);
                regs.rbp = rd32(c + 180); regs.rip = rd32(c + 184); regs.rsp = rd32(c + 196);
                regs.rflags = (regs.rflags & ~0xcd5ull) | (rd32(c + 192) & 0xcd5u);
                return true;
            }
            if (disp == 1u) { // ExceptionContinueSearch: walk FS:[0] chain
                const uint32_t next_frame = rd32(f.arg1);
                if (next_frame && next_frame != 0xffffffffu && next_frame != f.arg1 && gptr(next_frame, 8)) {
                    const uint32_t next_handler = rd32(next_frame + 4);
                    if (next_handler && gptr(next_handler, 1) && _cb_frames.size() < 256) {
                        const uint32_t args[] = {f.arg0, next_frame, c, 0};
                        regs.rflags &= ~0x400ull;
                        regs.rsp = f.arg0;
                        invoke_callback(regs, next_handler, args, 4, false);
                        _cb_frames.back().exception_context = c;
                        return true;
                    }
                }
            }
            return false;
        }
        const CallbackFrame f = _cb_frames.back();
        _cb_frames.pop_back();
        if (f.is_mm_timer) {
            _in_mm_timer = false;
            regs.rcx = f.saved_ecx;
            regs.rdx = f.saved_edx;
            regs.rflags = f.saved_flags;
        }
        regs.rip = f.saved_rip;
        regs.rsp = f.saved_rsp;
        regs.rax = f.preserve_eax ? f.saved_eax : static_cast<uint32_t>(regs.rcx);
        if (f.enum_next) {
            if (static_cast<uint32_t>(regs.rcx)) enum_input_next(regs, f.fn_va, f.arg1, f.arg0, f.enum_mouse, f.enum_flags, f.enum_next);
            else heap_free(f.arg0);
        }
        return true;
    }
    if (id == kApiThreadExit) {
        exit_current_thread(machine, regs, static_cast<uint32_t>(regs.rcx));
        return !machine.stopped();
    }
    if (id == kApiDialogLoop) {
        handle_dialog_loop(machine, regs);
        return !machine.stopped();
    }
    if (id >= _thunks.size() || !_thunks[id].fn) {
        fprintf(stderr, "vrtl[win]: invalid API thunk id=%u at rip=0x%x\n", id, static_cast<uint32_t>(regs.rip));
        machine.stop(Machine::Stop::kError);
        return false;
    }
    const size_t depth_before = _cb_frames.size();
    const size_t thr_before = _cur_thread;
    const size_t dlg_before = _dlg_stack.size();
    const uint32_t a0 = (_trace || id == _tls_free_id) ? arg(regs, 0) : 0u;
    const uint32_t a1 = _trace ? arg(regs, 1) : 0u;
    const uint32_t ret = (this->*_thunks[id].fn)(machine, regs);
    if (id == _tls_alloc_id || id == _tls_free_id) sync_tls_teb(id, ret, a0);
    if (_trace) {
        const ThunkEntry& te = _thunks[id];
        if (te.name != "EnterCriticalSection" && te.name != "LeaveCriticalSection" &&
            te.name != "InitializeCriticalSection" && (_trace >= 3u || te.name != "toupper")) {
            if (te.name == "CreateFileA" || te.name == "GetFileAttributesA" ||
                te.name == "GetDriveTypeA" || te.name == "LoadLibraryA" ||
                te.name == "GetModuleHandleA" || te.name == "FindFirstFileA") {
                fprintf(stderr, "win: %s!%s(\"%s\", 0x%x) -> 0x%x\n",
                        te.dll.c_str(), te.name.c_str(), a0 ? read_cstr(a0, 128u).c_str() : "", a1, ret);
            } else if (te.name == "RegOpenKeyExA" || te.name == "RegCreateKeyExA" ||
                       te.name == "RegQueryValueExA" || te.name == "RegSetValueExA") {
                fprintf(stderr, "win: %s!%s(0x%x, \"%s\") -> 0x%x\n",
                        te.dll.c_str(), te.name.c_str(), a0, a1 ? read_cstr(a1, 128u).c_str() : "", ret);
            } else if (te.name == "ReadFile" && _trace >= 2u) {
                fprintf(stderr, "win: kernel32.dll!ReadFile(h=0x%x, dst=0x%x, want=0x%x, ovl=0x%x) -> 0x%x\n",
                        a0, a1, arg(regs, 2), arg(regs, 4), ret);
            } else if (_trace >= 2u || (te.name != "SetFilePointer" && te.name != "ReadFile")) {
                fprintf(stderr, "win: %s!%s(0x%x, 0x%x) -> 0x%x\n", te.dll.c_str(), te.name.c_str(), a0, a1, ret);
            }
        }
    }
    // Only write EAX if handler did not push a callback, enter/exit a dialog, or switch threads
    if (_cb_frames.size() == depth_before && _cur_thread == thr_before && _dlg_stack.size() == dlg_before) {
        regs.rax = ret;
        // Fire due multimedia timers (timeSetEvent) on the main thread
        if (!_mm_timers.empty() && !_in_mm_timer && _cur_thread == 0u && _dlg_stack.empty()) {
            (void)pump_mm_timers(regs);
        }
        // Periodically time-slice between runnable guest threads
        if (_cb_frames.size() == depth_before && _threads.size() > 1u && (++_api_slice_ticks & 31u) == 0u) {
            (void)yield_thread(machine, regs, false);
        }
    }
    if (machine.stopped()) return false;
    return true;
}

int Win::user_syscall_fast(Machine& machine, abi::x86::VmRun& run) {
    if (_win16) return 0;
    if (!_hw_vmx_svm) return 0;
    const uint32_t id = static_cast<uint32_t>(run.rax);
    if (id >= _thunks.size()) return 0; // sentinel (callback return / thread exit / dialog loop) or invalid
    const ThunkEntry& te = _thunks[id];
    if (!te.fn || te.mode == ThunkMode::kFull) return 0;
    if (te.mode == ThunkMode::kFullIfMt && (_threads.size() > 1u || _kbd_hook_va != 0u)) return 0;
    if (_threads.size() > 1u && ((_api_slice_ticks + 1u) & 31u) == 0u) return 0;
    if (!_mm_timers.empty() && !_in_mm_timer && _cur_thread == 0u && _dlg_stack.empty()) {
        if (te.fn == &Win::k32_sleep) return 0;
        const uint32_t now = tick_ms();
        for (const MmTimer& mt : _mm_timers) {
            if (static_cast<int32_t>(now - mt.next_fire_ms) >= 0) return 0;
        }
    }

    abi::x86::VmRegs tmp{};
    tmp.rax = run.rax;
    tmp.rsp = static_cast<uint32_t>(run.rcx);
    tmp.rip = run.rip;
    const uint32_t a0 = (_trace || id == _tls_free_id) ? arg(tmp, 0) : 0u;
    const uint32_t a1 = _trace ? arg(tmp, 1) : 0u;
    const uint32_t ret = (this->*te.fn)(machine, tmp);
    if (id == _tls_alloc_id || id == _tls_free_id) sync_tls_teb(id, ret, a0);
    if (_trace) {
        if (te.name != "EnterCriticalSection" && te.name != "LeaveCriticalSection" &&
            te.name != "InitializeCriticalSection" && (_trace >= 3u || te.name != "toupper")) {
            if (te.name == "CreateFileA" || te.name == "GetFileAttributesA" ||
                te.name == "GetDriveTypeA" || te.name == "LoadLibraryA" ||
                te.name == "GetModuleHandleA" || te.name == "FindFirstFileA") {
                fprintf(stderr, "win: %s!%s(\"%s\", 0x%x) -> 0x%x\n",
                        te.dll.c_str(), te.name.c_str(), a0 ? read_cstr(a0, 128u).c_str() : "", a1, ret);
            } else if (te.name == "RegOpenKeyExA" || te.name == "RegCreateKeyExA" ||
                       te.name == "RegQueryValueExA" || te.name == "RegSetValueExA") {
                fprintf(stderr, "win: %s!%s(0x%x, \"%s\") -> 0x%x\n",
                        te.dll.c_str(), te.name.c_str(), a0, a1 ? read_cstr(a1, 128u).c_str() : "", ret);
            } else if (te.name == "ReadFile" && _trace >= 2u) {
                fprintf(stderr, "win: kernel32.dll!ReadFile(h=0x%x, dst=0x%x, want=0x%x, ovl=0x%x) -> 0x%x\n",
                        a0, a1, arg(tmp, 2), arg(tmp, 4), ret);
            } else if (_trace >= 2u || (te.name != "SetFilePointer" && te.name != "ReadFile")) {
                fprintf(stderr, "win: %s!%s(0x%x, 0x%x) -> 0x%x\n", te.dll.c_str(), te.name.c_str(), a0, a1, ret);
            }
        }
    }
    if (_threads.size() > 1u) ++_api_slice_ticks;
    if (machine.stopped()) return -1;
    run.rax = ret;
    run.flags |= abi::x86::kVmRunGprs;
    return 1;
}

} // namespace vrtl
