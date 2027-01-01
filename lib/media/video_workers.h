// Synchronous parallel bands for video filters and pixel conversion.
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <pthread.h>
#include <unistd.h>

namespace media {

// One caller owns a pool. Each pass joins before returning, so worker
// callbacks may borrow the frame and scratch space of the calling thread.
class VideoWorkers {
public:
    static constexpr int kMax = 4;
    VideoWorkers() = default;
    VideoWorkers(const VideoWorkers&) = delete;
    VideoWorkers& operator=(const VideoWorkers&) = delete;
    ~VideoWorkers() {
        if (count_ > 1) {
            pthread_mutex_lock(&lock_);
            stop_ = true;
            pthread_cond_broadcast(&start_);
            pthread_mutex_unlock(&lock_);
            for (int i = 1; i < count_; ++i) pthread_join(threads_[i - 1], nullptr);
        }
        pthread_cond_destroy(&start_);
        pthread_cond_destroy(&done_);
        pthread_mutex_destroy(&lock_);
    }

    // Lazy startup. The caller processes band zero even if no thread can be created.
    void start(int limit = kMax) {
        if (started_) return;
        started_ = true;
        const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        while (count_ < cpus && count_ < limit && count_ < kMax) {
            auto& worker = workers_[count_ - 1];
            worker = {this, count_};
            if (pthread_create(&threads_[count_ - 1], nullptr, entry, &worker)) break;
            ++count_;
        }
    }

    template<class F> void run(const F& fn) {
        if (count_ == 1) return fn(0, 1);
        pthread_mutex_lock(&lock_);
        job_ = &fn;
        call_ = [](const void* job, int i, int n) { (*static_cast<const F*>(job))(i, n); };
        pending_ = count_ - 1;
        ++generation_;
        pthread_cond_broadcast(&start_);
        pthread_mutex_unlock(&lock_);
        fn(0, count_);
        pthread_mutex_lock(&lock_);
        while (pending_) pthread_cond_wait(&done_, &lock_);
        pthread_mutex_unlock(&lock_);
    }

    // Each participating worker starts with its own index, then takes
    // remaining independent jobs as it finishes. No ticket for small batches.
    template<class F> void run_jobs(int jobs, const F& fn) {
        int next = 0;
        run([&](int i, int n) {
            if (i >= jobs) return;
            fn(i, i);
            if (jobs <= n) return;
            for (;;) {
                const int j = n + __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
                if (j >= jobs) return;
                fn(i, j);
            }
        });
    }

private:
    struct Worker { VideoWorkers* pool; int index; };
    static void* entry(void* arg) {
        Worker w = *static_cast<Worker*>(arg);
        w.pool->work(w.index);
        return nullptr;
    }

    void work(int index) {
        unsigned last = 0;
        pthread_mutex_lock(&lock_);
        for (;;) {
            while (!stop_ && last == generation_) pthread_cond_wait(&start_, &lock_);
            if (stop_) break;
            last = generation_;
            pthread_mutex_unlock(&lock_);
            call_(job_, index, count_);
            pthread_mutex_lock(&lock_);
            if (!--pending_) pthread_cond_signal(&done_);
        }
        pthread_mutex_unlock(&lock_);
    }

    Worker workers_[kMax - 1];
    pthread_t threads_[kMax - 1];
    pthread_mutex_t lock_ = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t start_ = PTHREAD_COND_INITIALIZER, done_ = PTHREAD_COND_INITIALIZER;
    int count_ = 1, pending_ = 0;
    unsigned generation_ = 0;
    bool started_ = false, stop_ = false;
    const void* job_ = nullptr;
    void (*call_)(const void*, int, int) = nullptr;
};

} // namespace media
