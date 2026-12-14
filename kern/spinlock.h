// Freestanding SMP spinlock for microkernel synchronization
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stdint.h>

namespace kern {

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    asm volatile("pause" ::: "memory");
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#elif defined(__riscv)
    asm volatile("nop" ::: "memory");
#else
    asm volatile("" ::: "memory");
#endif
}

class SpinLock {
public:
    constexpr SpinLock() = default;

    void lock() {
        for (;;) {
            if (!__atomic_exchange_n(&locked_, 1u, __ATOMIC_ACQUIRE)) {
                return;
            }
            while (__atomic_load_n(&locked_, __ATOMIC_RELAXED) != 0u) {
                cpu_relax();
            }
        }
    }

    bool try_lock() {
        return !__atomic_exchange_n(&locked_, 1u, __ATOMIC_ACQUIRE);
    }

    void unlock() {
        __atomic_store_n(&locked_, 0u, __ATOMIC_RELEASE);
    }

    void reset() {
        __atomic_store_n(&locked_, 0u, __ATOMIC_RELAXED);
    }

    bool is_locked() const {
        return __atomic_load_n(&locked_, __ATOMIC_RELAXED) != 0u;
    }

private:
    alignas(64) mutable volatile uint32_t locked_ = 0u;
};

class SpinLockGuard {
public:
    explicit SpinLockGuard(SpinLock& lock) : lock_(lock) { lock_.lock(); }
    ~SpinLockGuard() { lock_.unlock(); }
    SpinLockGuard(const SpinLockGuard&) = delete;
    SpinLockGuard& operator=(const SpinLockGuard&) = delete;

private:
    SpinLock& lock_;
};

} // namespace kern
