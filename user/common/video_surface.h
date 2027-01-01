// Direct software video output through the shared DRM 2D interface.
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "drm2d.h"
#include <vector>

namespace video {

class Surface {
public:
    explicit Surface(abi::IoRing& ring) : drm_(ring) {}
    ~Surface() { drm_.destroy(handle_); }

    // Reserve the complete picture before exposing any row to workers.
    // Commands have a 16-bit size, so a frame can span several uploads.
    // Leave room for every header and the trailing present: an implicit
    // submit during setup would invalidate earlier pointers.
    bool prepare(uint32_t w, uint32_t h) {
        if (!w || !h || w > 16384 || h > 16384) return false;
        const uint32_t max_rows = usr::Drm2d::kMaxCmdBytes / (4 * w);
        const uint32_t bytes = 4 * w * h + 32 * ((h + max_rows - 1) / max_rows) + 96 + sizeof(abi::DrmReq);
        if (bytes > abi::kDrmShmBulkBytes || !drm_.open(bytes) || drm_.fmt != format_ ||
            w > drm_.width || h > drm_.height) return false;
        const uint32_t band = drm_.max_tex_write_bytes() / (4 * w);
        if (!band || uint64_t(w) * h + 8 * ((h + band - 1) / band) + 24 > drm_.room()) return false;
        if (!handle_ || width_ != w || height_ != h) {
            drm_.destroy(handle_);
            handle_ = drm_.create(format_, w, h);
            if (!handle_) return false;
            width_ = w;
            height_ = h;
            rows_.resize(h);
        }
        for (uint32_t y = 0; y < h;) {
            uint32_t n = h - y;
            auto* dst = drm_.begin_tex_write(handle_, format_, 0, y, w, n);
            if (!dst) return false;
            for (uint32_t i = 0; i < n; ++i) rows_[y++] = dst + i * w * 4;
        }
        return true;
    }

    // Each row accepts BGRA bytes (little-endian XRGB) until present.
    uint8_t* const* rows() const { return rows_.data(); }

    bool present() {
        drm_.begin(abi::GpuCmdOp::kPresent);
        drm_.put(handle_, 0u, 0u, width_, height_, 0u);
        drm_.end();
        return drm_.submit() == 0;
    }

private:
    static constexpr auto format_ = abi::Fmt2d::kXrgb8888;
    usr::Drm2d drm_;
    uint32_t handle_ = 0, width_ = 0, height_ = 0;
    std::vector<uint8_t*> rows_;
};

} // namespace video
