// Position of an open file, shared by all descriptors and processes that have it
// Copyright (C) 2026-2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "shm_map.h"

namespace usr {

inline int32_t file_position(abi::IoRing& ring, int32_t fd, abi::PositionOp op, uint64_t& at) {
    const abi::Sqe sq = make_sqe(abi::OpCode::kFilePosition, static_cast<uint32_t>(fd), reinterpret_cast<uintptr_t>(&at), sizeof(at), op, 0);
    int32_t r;
    while ((r = ring_call(ring, sq)) == abi::kErrAgain) {} // waited for another holder
    return r;
}

// Holds the position over a read or write and sets it to `at` in the end. Pipes have none.
class FilePosition {
    abi::IoRing& ring_;
    int32_t fd_;

public:
    uint64_t at = 0;

private:
    bool has_; // set with `at`

public:
    FilePosition(abi::IoRing& ring, int32_t fd, bool has = true)
        : ring_(ring), fd_(fd), has_(has && file_position(ring, fd, abi::kPositionHold, at) == 0) {}
    ~FilePosition() {
        if (has_) (void)file_position(ring_, fd_, abi::kPositionSet, at);
    }
    FilePosition(const FilePosition&) = delete;
    FilePosition& operator=(const FilePosition&) = delete;
};

// Size of an open file as a server of files knows it, otherwise `other`.
inline uint64_t file_size(abi::IoRing& ring, int32_t fd, uint64_t other) {
    abi::StatInfo info{};
    abi::Sqe sq = make_sqe(abi::OpCode::kStat, static_cast<uint32_t>(fd), 0, 0, 0, 0);
    sq.aux[0] = reinterpret_cast<uintptr_t>(&info);
    int32_t r;
    while ((r = ring_call(ring, sq)) == abi::kErrAgain) (void)ring_call(ring, make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 0));
    return r == 0 && info.kind == 1 ? info.size : other;
}

// Reads at the position of an open file or from a pipe; servers need shared memory for it.
class FileReader {
    uint32_t shm_ = 0;
    const char* page_ = nullptr;

public:
    int32_t read(abi::IoRing& ring, int32_t fd, char* to, size_t len) {
        if (shm_ == 0) {
            const int32_t id = ring_call(ring, make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096, 0, 0));
            if (id <= 0) return abi::kErrNoMem;
            shm_ = static_cast<uint32_t>(id);
            page_ = reinterpret_cast<const char*>(shm_map(ring, shm_, 4096));
        }
        if (!page_) return abi::kErrNoMem;
        FilePosition pos(ring, fd);
        abi::Sqe sq = make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, static_cast<uint32_t>(len < 2048u ? len : 2048u), 0, 0);
        sq.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        sq.aux[0] = shm_;
        sq.aux[1] = pos.at;
        int32_t n;
        while ((n = ring_call(ring, sq)) == abi::kErrAgain) {}
        for (int32_t i = 0; i < n; ++i) to[i] = page_[i];
        if (n > 0) pos.at += static_cast<uint32_t>(n);
        return n;
    }
};

// Writes everything at the position of an open file or into a pipe.
// A caller draining a stream can reuse a page across synchronous writes.
template<bool Shared>
inline bool write_all_impl(abi::IoRing& ring, int32_t fd, const char* data, size_t len, SharedPage* page) {
    const int32_t status = ring_call(ring, make_sqe(abi::OpCode::kFileStatus, static_cast<uint32_t>(fd), 0, 0, abi::kStatusGet, 0));
    const bool pipe = status >= 0 && (status & abi::kStatusPipe);
    if (status < 0 || !(status & abi::kStatusServer)) page = nullptr;
    FilePosition pos(ring, fd, !pipe);
    while (len > 0) {
        const size_t limit = pipe || (Shared && page) ? SharedPage::kBytes : sizeof(abi::IpcMsg::data);
        const size_t count = len < limit ? len : limit;
        int32_t n;
        if (Shared && page && count > sizeof(abi::IpcMsg::data)) {
            n = page->write(fd, data, static_cast<uint32_t>(count), pos.at);
            if (!page->data()) { // Could not allocate the page. No write was submitted.
                page = nullptr;
                continue;
            }
        } else {
            // Pipes take the entire buffer. Services accept up to the inline payload.
            abi::Sqe sq = make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd), reinterpret_cast<uintptr_t>(data), static_cast<uint32_t>(count), 0, 53);
            sq.flags = abi::kSqeFlagWaitReply;
            sq.aux[1] = pos.at;
            n = call_service(ring, sq);
        }
        if (n <= 0 || static_cast<size_t>(n) > count) return false;
        pos.at += static_cast<uint32_t>(n);
        data += n;
        len -= static_cast<size_t>(n);
    }
    if (status >= 0 && (static_cast<uint32_t>(status) & abi::kOpenAppend)) pos.at = file_size(ring, fd, pos.at);
    return true;
}

inline bool write_all(abi::IoRing& ring, int32_t fd, const char* data, size_t len) {
    return write_all_impl<false>(ring, fd, data, len, nullptr);
}

inline bool write_all(abi::IoRing& ring, int32_t fd, const char* data, size_t len, SharedPage& page) {
    return write_all_impl<true>(ring, fd, data, len, &page);
}

} // namespace usr
