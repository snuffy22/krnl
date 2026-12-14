// User-space freestanding runtime memory allocator declarations
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "abi/ring.h"
#include "abi/syscall.h"

namespace usr {

// Initialize the dynamic user-space heap allocator (backed by OpCode::kMap); later calls are no-ops.
void init_heap(abi::IoRing* ring);

// Freestanding 16-byte-aligned dynamic allocator with free-list coalescing.
void* malloc(size_t size);
void  free(void* ptr);

// String utilities.
size_t str_len(const char* s);
bool   str_eq(const char* a, const char* b);

// Plan 9 / microkernel convenience wrappers.
int32_t open(abi::IoRing& ring, const char* path, uint32_t flags);
int32_t read(abi::IoRing& ring, int32_t fd, void* buf, size_t len);
int32_t write(abi::IoRing& ring, int32_t fd, const void* buf, size_t len);
int32_t close(abi::IoRing& ring, int32_t fd);
int32_t bind(abi::IoRing& ring, const char* alias, const char* target);
int32_t unlink(abi::IoRing& ring, const char* path);
int32_t pipe(abi::IoRing& ring, int32_t fds[2]);
int32_t spawn(abi::IoRing& ring, const char* mod_name, uint32_t flags = 0);
int32_t wait(abi::IoRing& ring, int32_t task_id);
void*   map_pages(abi::IoRing& ring, size_t bytes);
[[noreturn]] void exit(abi::IoRing& ring, uint32_t code);

} // namespace usr
