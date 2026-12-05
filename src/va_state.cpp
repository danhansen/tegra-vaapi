#include "va_state.hpp"

#include <algorithm>
#include <chrono>

namespace tegra::va {

Display::Display(int fd) : device(std::make_shared<DrmDevice>(fd)), vic_(device),
                          worker_(&Display::process, this) {}

Display::~Display()
{
    {
        std::lock_guard lock(mutex);
        stopping_ = true;
    }
    ready_.notify_all();
    worker_.join();
}

VAStatus Display::enqueue(Picture &picture)
{
    if (stopping_ || jobs_.size() >= 64)
        return VA_STATUS_ERROR_HW_BUSY;
    if (picture.source->failure != VA_STATUS_SUCCESS ||
        picture.destination->failure != VA_STATUS_SUCCESS)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    try {
        jobs_.push_back({picture.source, picture.destination});
    } catch (const std::bad_alloc &) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    ++picture.source->pending;
    ++picture.destination->pending;
    picture = {};
    ready_.notify_all();
    return VA_STATUS_SUCCESS;
}

VAStatus Display::wait(Surface &surface, std::unique_lock<std::mutex> &lock,
                       std::uint64_t timeout_ns)
{
    const auto finished = [&] { return surface.pending == 0 && !surface.cpu_busy; };
    if (timeout_ns == VA_TIMEOUT_INFINITE)
        ready_.wait(lock, finished);
    else {
        constexpr auto chunk = std::chrono::hours(24);
        constexpr auto chunk_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(chunk).count());
        while (timeout_ns > chunk_ns && !ready_.wait_for(lock, chunk, finished))
            timeout_ns -= chunk_ns;
        if (!finished() && !ready_.wait_for(lock, std::chrono::nanoseconds(timeout_ns), finished))
            return VA_STATUS_ERROR_TIMEDOUT;
    }
    return surface.failure;
}

void Display::process()
{
    std::unique_lock lock(mutex);
    for (;;) {
        ready_.wait(lock, [&] {
            if (jobs_.empty())
                return stopping_;
            const auto &job = jobs_.front();
            return !job.source->cpu_busy && !job.destination->cpu_busy;
        });
        if (jobs_.empty())
            return;
        auto job = std::move(jobs_.front());
        jobs_.pop_front();
        auto result = job.source->failure != VA_STATUS_SUCCESS
            ? job.source->failure : job.destination->failure;
        lock.unlock();
        if (result == VA_STATUS_SUCCESS) {
            try {
                vic_.blit_nv12(job.source->backing, job.source->layout,
                               job.destination->backing, job.destination->layout);
            } catch (...) {
                result = VA_STATUS_ERROR_OPERATION_FAILED;
            }
        }
        lock.lock();
        if (result != VA_STATUS_SUCCESS) {
            if (job.source->backing->poisoned())
                job.source->failure = result;
            job.destination->failure = result;
        }
        --job.source->pending;
        --job.destination->pending;
        ready_.notify_all();
        lock.unlock();
        job = {};
        lock.lock();
    }
}

}  // namespace tegra::va
