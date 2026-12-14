// Heap construction helpers over the user allocator (no global operator new in the runtime)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "usr/usr.h"
#include <stddef.h>

#if __STDC_HOSTED__
#include <new>
#else
inline void* operator new(size_t, void* p) noexcept { return p; }
#endif

namespace gpu {

template <class T> T* make() {
    void* m = usr::malloc(sizeof(T));
    return m ? new (m) T() : nullptr;
}

template <class T> void destroy(T* p) {
    if (!p) return;
    p->~T();
    usr::free(p);
}

} // namespace gpu
