// Navi 23 flat VMID 0 page table for client buffers.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/vec.h"
#include <stdint.h>

namespace fb::rdna {

struct Device;
struct Gart {
    static constexpr uint64_t page = 4096, bytes = 256ull << 20, table_bytes = bytes / page * 8;
    // One page of PTEs before the client entries, plus a private page for CPG.
    static constexpr uint64_t client_va = page / sizeof(uint64_t) * page;
    static constexpr uint64_t reserved = page + table_bytes + page;
    static constexpr uint64_t limit = 1ull << 48;
    struct Map {
        uint64_t off, size;
        uint8_t* cpu;
    };
    gpu::Vec<Map> maps; // ordered by offset, holes reused after TLB acknowledgement
    uint64_t first = 0;
    volatile uint64_t* pt = nullptr;
    uint32_t context = 0, saved[17]{};
    uint32_t bdf = 0, mapped = 0;
    bool supported = false, active = false;

    uint8_t* host(uint64_t off, uint64_t size) const {
        if (!first || off < first || off - first >= bytes) return nullptr;
        size_t lo = 0, hi = maps.size();
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            const Map& m = maps[mid];
            if (off < m.off) hi = mid;
            else if (off - m.off >= m.size) lo = mid + 1;
            else return size <= m.size - (off - m.off) ? m.cpu + (off - m.off) : nullptr;
        }
        return nullptr;
    }
};

bool gart_enable(Device& d);
void gart_stop(Device& d);

} // namespace fb::rdna
