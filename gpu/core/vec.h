// Minimal growable array for trivially copyable element types
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "usr/usr.h"
#include <stddef.h>
#include <stdint.h>

namespace gpu {

// No exceptions: failed growth sets a sticky error flag and drops the element.
template <class T> class Vec {
public:
    constexpr Vec() = default;
    Vec(const Vec&) = delete;
    Vec& operator=(const Vec&) = delete;
    Vec(Vec&& o) noexcept : p_(o.p_), n_(o.n_), cap_(o.cap_), err_(o.err_) { o.p_ = nullptr, o.n_ = o.cap_ = 0; }
    Vec& operator=(Vec&& o) noexcept {
        if (this != &o) {
            reset();
            p_ = o.p_, n_ = o.n_, cap_ = o.cap_, err_ = o.err_;
            o.p_ = nullptr, o.n_ = o.cap_ = 0;
        }
        return *this;
    }
    ~Vec() { usr::free(p_); }

    bool reserve(size_t n) {
        if (n <= cap_) return true;
        size_t c = cap_ ? cap_ : 8;
        while (c < n) c *= 2;
        auto* q = static_cast<T*>(usr::malloc(c * sizeof(T)));
        if (!q) return !(err_ = true);
        for (size_t i = 0; i < n_; ++i) q[i] = p_[i];
        usr::free(p_);
        p_ = q, cap_ = c;
        return true;
    }
    bool push(const T& v) {
        if (n_ == cap_ && !reserve(n_ + 1)) return false;
        p_[n_++] = v;
        return true;
    }
    // Grows with value-initialized elements or shrinks.
    bool resize(size_t n) {
        if (!reserve(n)) return false;
        for (size_t i = n_; i < n; ++i) p_[i] = T{};
        n_ = n;
        return true;
    }
    bool append(const T* v, size_t n) {
        if (!reserve(n_ + n)) return false;
        for (size_t i = 0; i < n; ++i) p_[n_ + i] = v[i];
        n_ += n;
        return true;
    }
    bool copy_from(const Vec& o) {
        clear();
        return append(o.p_, o.n_);
    }

    void clear() { n_ = 0; }
    void pop() { if (n_) --n_; }
    void reset() {
        usr::free(p_);
        p_ = nullptr, n_ = cap_ = 0, err_ = false;
    }

    size_t size() const { return n_; }
    bool empty() const { return !n_; }
    bool failed() const { return err_; }
    T* data() { return p_; }
    const T* data() const { return p_; }
    T& operator[](size_t i) { return p_[i]; }
    const T& operator[](size_t i) const { return p_[i]; }
    T& back() { return p_[n_ - 1]; }
    const T& back() const { return p_[n_ - 1]; }
    T* begin() { return p_; }
    T* end() { return p_ + n_; }
    const T* begin() const { return p_; }
    const T* end() const { return p_ + n_; }

private:
    T* p_ = nullptr;
    size_t n_ = 0, cap_ = 0;
    bool err_ = false;
};

} // namespace gpu
