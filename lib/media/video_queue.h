// Bounded decode-ahead for a single producer and presentation thread.
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <pthread.h>

namespace media {

// Slots belong to the caller. A slot becomes writable again only after
// show() returns. Both callbacks can therefore use the same upload memory.
class VideoQueue {
public:
    enum class Result { Frame, End, Error };

    VideoQueue() = default;
    VideoQueue(const VideoQueue&) = delete;
    VideoQueue& operator=(const VideoQueue&) = delete;
    ~VideoQueue() {
        pthread_cond_destroy(&changed_);
        pthread_mutex_destroy(&lock_);
    }

    // Wait for prefill frames on startup, or all the frames of a shorter clip.
    // Report a decode error after draining any earlier complete frames.
    template<class Decode, class Show>
    bool play(int slots, int prefill, Decode decode, Show show) {
        if (slots < 1 || prefill < 1 || prefill > slots) return false;
        count_ = 0;
        stop_ = false;
        state_ = Result::Frame;
        auto produce = [&] {
            int next = 0;
            pthread_mutex_lock(&lock_);
            while (!stop_) {
                while (!stop_ && count_ == slots) pthread_cond_wait(&changed_, &lock_);
                if (stop_) break;
                pthread_mutex_unlock(&lock_);
                const auto r = decode(next);
                pthread_mutex_lock(&lock_);
                state_ = r;
                if (r == Result::Frame) {
                    ++count_;
                    next = (next + 1) % slots;
                }
                pthread_cond_signal(&changed_);
                if (r != Result::Frame) break;
            }
            pthread_mutex_unlock(&lock_);
        };
        pthread_t thread;
        auto entry = [](void* f) -> void* { (*static_cast<decltype(produce)*>(f))(); return nullptr; };
        if (slots == 1 || pthread_create(&thread, nullptr, entry, &produce)) {
            for (;;) {
                const auto r = decode(0);
                if (r != Result::Frame) return r == Result::End;
                if (!show(0)) return false;
            }
        }
        int next = 0;
        pthread_mutex_lock(&lock_);
        for (;;) {
            while (count_ < prefill && state_ == Result::Frame) pthread_cond_wait(&changed_, &lock_);
            if (!count_) break;
            prefill = 1;
            pthread_mutex_unlock(&lock_);
            const bool ok = show(next);
            pthread_mutex_lock(&lock_);
            --count_;
            stop_ = !ok;
            pthread_cond_signal(&changed_);
            if (!ok) break;
            next = (next + 1) % slots;
        }
        pthread_mutex_unlock(&lock_);
        pthread_join(thread, nullptr);
        return !stop_ && state_ == Result::End;
    }

private:
    pthread_mutex_t lock_ = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t changed_ = PTHREAD_COND_INITIALIZER;
    int count_ = 0;
    bool stop_ = false;
    Result state_ = Result::Frame;
};

} // namespace media
