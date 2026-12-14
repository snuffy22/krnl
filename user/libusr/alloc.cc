// User-space freestanding bump/free-list heap allocator
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "usr/usr.h"
#include "../common/ring_client.h"

namespace usr {

namespace {

struct alignas(16) BlockHeader {
    size_t size;
    BlockHeader* next;
    uint32_t is_free;
    uint32_t magic;
};

constexpr uint32_t kAllocMagic = 0x4B524E4Cu; // "KRNL"

abi::IoRing* g_heap_ring = nullptr;
BlockHeader* g_heap_head = nullptr;

size_t align16(size_t n) {
    return (n + 15u) & ~static_cast<size_t>(15u);
}

BlockHeader* grow_heap(size_t min_bytes) {
    if (!g_heap_ring) return nullptr;
    const size_t total = min_bytes + sizeof(BlockHeader);
    const size_t pages = (total + 4095u) / 4096u;
    const size_t map_len = pages * 4096u;
    void* mem = map_pages(*g_heap_ring, map_len);
    if (!mem) return nullptr;

    auto* blk = static_cast<BlockHeader*>(mem);
    blk->size = map_len - sizeof(BlockHeader);
    blk->next = nullptr;
    blk->is_free = 1;
    blk->magic = kAllocMagic;

    if (!g_heap_head) {
        g_heap_head = blk;
    } else {
        BlockHeader* cur = g_heap_head;
        while (cur->next) cur = cur->next;
        cur->next = blk;
    }
    return blk;
}

} // namespace

// Idempotent so libraries can make sure the heap exists without dropping the caller's blocks.
void init_heap(abi::IoRing* ring) {
    if (g_heap_ring) return;
    g_heap_ring = ring;
    g_heap_head = nullptr;
}

void* malloc(size_t size) {
    if (size == 0) return nullptr;
    const size_t req = align16(size);

    for (int pass = 0; pass < 2; ++pass) {
        BlockHeader* cur = g_heap_head;
        while (cur) {
            if (cur->is_free && cur->size >= req) {
                if (cur->size >= req + sizeof(BlockHeader) + 16u) {
                    auto* split = reinterpret_cast<BlockHeader*>(
                        reinterpret_cast<uint8_t*>(cur + 1) + req);
                    split->size = cur->size - req - sizeof(BlockHeader);
                    split->next = cur->next;
                    split->is_free = 1;
                    split->magic = kAllocMagic;
                    cur->size = req;
                    cur->next = split;
                }
                cur->is_free = 0;
                return static_cast<void*>(cur + 1);
            }
            cur = cur->next;
        }
        if (pass == 0 && !grow_heap(req)) return nullptr;
    }
    return nullptr;
}

void free(void* ptr) {
    if (!ptr) return;
    auto* blk = static_cast<BlockHeader*>(ptr) - 1;
    if (blk->magic != kAllocMagic) return;
    blk->is_free = 1;

    // Coalesce adjacent contiguous free blocks.
    BlockHeader* cur = g_heap_head;
    while (cur && cur->next) {
        const auto cur_end = reinterpret_cast<uintptr_t>(cur + 1) + cur->size;
        if (cur->is_free && cur->next->is_free &&
            cur_end == reinterpret_cast<uintptr_t>(cur->next)) {
            cur->size += sizeof(BlockHeader) + cur->next->size;
            cur->next = cur->next->next;
        } else {
            cur = cur->next;
        }
    }
}

size_t str_len(const char* s) {
    size_t n = 0;
    while (s[n] != '\0') ++n;
    return n;
}

bool str_eq(const char* a, const char* b) {
    size_t i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) return false;
        ++i;
    }
    return a[i] == '\0' && b[i] == '\0';
}

int32_t open(abi::IoRing& ring, const char* path, uint32_t flags) {
    int32_t r = abi::kErrAgain;
    while (r == abi::kErrAgain) {
        r = p9_open(ring, path, flags);
    }
    return r;
}

int32_t read(abi::IoRing& ring, int32_t fd, void* buf, size_t len) {
    return p9_read(ring, fd, buf, len);
}

int32_t write(abi::IoRing& ring, int32_t fd, const void* buf, size_t len) {
    return ring_call(ring, make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd),
                                    reinterpret_cast<uintptr_t>(buf),
                                    static_cast<uint32_t>(len), 0, 901));
}

int32_t close(abi::IoRing& ring, int32_t fd) {
    return ring_call(ring, make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 902));
}

int32_t bind(abi::IoRing& ring, const char* alias, const char* target) {
    abi::Sqe sqe = make_sqe(abi::OpCode::kBind, 0,
                            reinterpret_cast<uintptr_t>(alias),
                            static_cast<uint32_t>(str_len(alias)), 0, 903);
    sqe.aux[0] = reinterpret_cast<uintptr_t>(target);
    sqe.aux[1] = static_cast<uint64_t>(str_len(target));
    return ring_call(ring, sqe);
}

int32_t unlink(abi::IoRing& ring, const char* path) {
    int32_t r = abi::kErrAgain;
    while (r == abi::kErrAgain) {
        r = ring_call(ring, make_sqe(abi::OpCode::kUnlink, 0,
                                     reinterpret_cast<uintptr_t>(path),
                                     static_cast<uint32_t>(str_len(path)), 0, 908));
    }
    return r;
}

int32_t pipe(abi::IoRing& ring, int32_t fds[2]) {
    return ring_call(ring, make_sqe(abi::OpCode::kPipe, 0,
                                    reinterpret_cast<uintptr_t>(fds),
                                    sizeof(int32_t) * 2, 0, 904));
}

int32_t spawn(abi::IoRing& ring, const char* mod_name, uint32_t flags) {
    return ring_call(ring, make_sqe(abi::OpCode::kSpawn, 0,
                                    reinterpret_cast<uintptr_t>(mod_name),
                                    static_cast<uint32_t>(str_len(mod_name)), flags, 905));
}

int32_t wait(abi::IoRing& ring, int32_t task_id) {
    int32_t code = abi::kErrAgain;
    while (code == abi::kErrAgain) {
        code = ring_call(ring, make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(task_id), 0, 0, 0, 906));
    }
    return code;
}

void* map_pages(abi::IoRing& ring, size_t bytes) {
    uint64_t va = 0;
    abi::Sqe sqe = make_sqe(abi::OpCode::kMap, 0, 0, static_cast<uint32_t>(bytes), 0, 907);
    sqe.aux[0] = reinterpret_cast<uintptr_t>(&va);
    if (ring_call(ring, sqe) != 0 || va == 0) return nullptr;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(va));
}

[[noreturn]] void exit(abi::IoRing& ring, uint32_t code) {
    queue_exit(ring, code);
    abi::sys_ring_enter(&ring, 0);
    for (;;) {}
}

} // namespace usr
