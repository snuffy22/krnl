// First-fit address range allocator with coalescing free list
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "usr/usr.h"
#include <stdint.h>

namespace gpu {

class RangeHeap {
public:
    constexpr RangeHeap() = default;
    RangeHeap(const RangeHeap&) = delete;
    RangeHeap& operator=(const RangeHeap&) = delete;

    // Trivially destructible so it can live in constant-initialized state.
    void reset() {
        while (free_) {
            Node* n = free_;
            free_ = n->next;
            usr::free(n);
        }
    }

    bool init(uint64_t base, uint64_t size) {
        reset();
        free_ = make(base, size, nullptr);
        return free_ != nullptr;
    }

    // Returns the range start, or 0 on failure (address 0 is never handed out).
    [[nodiscard]] uint64_t alloc(uint64_t size, uint64_t align = 4096) {
        size = (size + 255) & ~uint64_t{255};
        for (Node** pp = &free_; *pp; pp = &(*pp)->next) {
            Node* n = *pp;
            const uint64_t start = (n->base + align - 1) & ~(align - 1);
            if (start == 0 || start + size > n->base + n->size) continue;
            const uint64_t head = start - n->base;
            const uint64_t tail = n->base + n->size - (start + size);
            if (tail) {
                Node* t = make(start + size, tail, n->next);
                if (!t) return 0;
                n->next = t;
            }
            if (head) {
                n->size = head;
            } else {
                *pp = n->next;
                usr::free(n);
            }
            return start;
        }
        return 0;
    }

    void release(uint64_t base, uint64_t size) {
        size = (size + 255) & ~uint64_t{255};
        Node** pp = &free_;
        while (*pp && (*pp)->base < base) pp = &(*pp)->next;
        Node* prev = (pp == &free_) ? nullptr : container(pp);
        if (prev && prev->base + prev->size == base) {
            prev->size += size;
            merge_next(prev);
            return;
        }
        Node* n = make(base, size, *pp);
        if (!n) return;
        *pp = n;
        merge_next(n);
    }

private:
    struct Node {
        uint64_t base, size;
        Node* next;
    };

    static Node* make(uint64_t base, uint64_t size, Node* next) {
        auto* n = static_cast<Node*>(usr::malloc(sizeof(Node)));
        if (n) *n = {base, size, next};
        return n;
    }

    static Node* container(Node** link) {
        return reinterpret_cast<Node*>(reinterpret_cast<char*>(link) - __builtin_offsetof(Node, next));
    }

    static void merge_next(Node* n) {
        Node* nx = n->next;
        if (nx && n->base + n->size == nx->base) {
            n->size += nx->size;
            n->next = nx->next;
            usr::free(nx);
        }
    }

    Node* free_ = nullptr;
};

} // namespace gpu
