#include "va_state.hpp"

#include <algorithm>
#include <chrono>
#include <limits>

namespace tegra::va {

namespace {
bool detect_h264(const std::shared_ptr<DrmDevice> &device)
{
    try {
        Channel channel(device->ioctl(), 0xf0);
        return channel.version() == 0x19 &&
               (channel.capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT);
    } catch (const std::system_error &) {
        return false;
    }
}
}

Display::Display(int fd) : device(std::make_shared<DrmDevice>(fd)),
                          h264_available(detect_h264(device)), vic_(device),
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

std::shared_ptr<GemBuffer> Display::allocate(Nv12Layout layout)
{
    return std::make_shared<GemBuffer>(device, layout.size());
}

std::shared_ptr<GemBuffer> Display::linear_for_readback(const Surface &surface)
{
    if (surface.backing)
        return surface.backing;
    auto linear = allocate(surface.layout);
    if (surface.decoded)
        vic_.detile_420(surface.decoded->pixels, surface.decoded->layout, linear, surface.layout,
                       VicRect{0, 0, surface.layout.width - 1, surface.layout.height - 1});
    return linear;
}

VAStatus Display::queue(Job job)
{
    if (stopping_ || jobs_.size() >= 64)
        return VA_STATUS_ERROR_HW_BUSY;
    if (job.source && !job.source->pending && job.source->failure != VA_STATUS_SUCCESS)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    jobs_.push_back(std::move(job));
    auto &queued = jobs_.back();
    if (queued.source)
        ++queued.source->pending;
    ++queued.destination->write_epoch;
    if (queued.decode) {
        for (auto &ref : queued.decode->refs)
            ++ref.surface->pending;
        queued.destination->scheduled = queued.decode->data.picture.id;
        queued.destination->scheduled_owner = queued.decode->session;
    } else {
        queued.destination->scheduled = 0;
        queued.destination->scheduled_owner.reset();
    }
    ++queued.destination->pending;
    ready_.notify_all();
    return VA_STATUS_SUCCESS;
}

VAStatus Display::enqueue(Picture &picture)
{
    return queue({picture.source, picture.destination, std::nullopt, picture.source_region});
}

VAStatus Display::retain_h264_references(Picture &picture)
{
    for (const auto &ref : picture.h264->references()) {
        auto surface = surfaces.lookup(ref.picture_id);
        if (!surface || surface == picture.destination || !surface->scheduled ||
            surface->scheduled_owner.lock() != picture.decode ||
            (!surface->pending && surface->failure != VA_STATUS_SUCCESS))
            return VA_STATUS_ERROR_INVALID_SURFACE;
        const auto identity = surface->scheduled;
        picture.retained.push_back({std::move(surface), identity});
    }
    return VA_STATUS_SUCCESS;
}

VAStatus Display::enqueue_h264(Picture &picture, H264DecodeData data)
{
    if (next_picture_id_ == std::numeric_limits<H264Slots::PictureId>::max())
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    if (data.references.size() != picture.retained.size())
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    for (const auto &ref : picture.retained)
        if (ref.surface->scheduled != ref.identity)
            return VA_STATUS_ERROR_INVALID_SURFACE;
    Decode decode_job{picture.decode, std::move(data), std::move(picture.retained)};
    decode_job.data.picture.id = ++next_picture_id_;
    return queue({nullptr, picture.destination, std::move(decode_job), std::nullopt});
}

NvdecH264Result Display::decode(const Decode &job)
{
    H264Picture picture = job.data.picture;
    for (std::size_t i = 0; i < job.refs.size(); ++i) {
        const auto &ref = job.refs[i];
        const auto &data = job.data.references[i];
        if (!ref.surface->decoded || ref.surface->resident != ref.identity)
            throw std::invalid_argument("VA H.264 reference backing has not decoded");
        picture.refs.push_back({ref.identity, ref.surface->decoded->pixels,
                                static_cast<std::uint16_t>(data.frame_idx),
                                data.TopFieldOrderCnt, data.BottomFieldOrderCnt,
                                (data.flags & VA_PICTURE_H264_LONG_TERM_REFERENCE) != 0});
    }
    auto &session = *job.session;
    try {
        if (picture.idr && (session.failed || !session.decoder ||
                            session.max_references != job.data.max_references)) {
            session.decoder.reset();
            session.decoder = std::make_unique<NvdecH264>(device, job.data.max_references,
                                                         session.width, session.height);
            session.max_references = job.data.max_references;
            session.failed = false;
        }
        if (session.failed || !session.decoder)
            throw std::invalid_argument("VA H.264 session requires an IDR");
        return session.decoder->decode(job.data.stream, picture);
    } catch (...) {
        // Pre-submit failures leave the decoder's committed references intact.
        // An unresolved submission may have written its destination scratch slot.
        session.failed = !session.decoder || session.decoder->requires_reset();
        throw;
    }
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
    if (surface.failure == VA_STATUS_SUCCESS && surface.poisoned())
        return VA_STATUS_ERROR_OPERATION_FAILED;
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
            if (job.destination->cpu_busy || (job.source && job.source->cpu_busy))
                return false;
            return !job.decode || std::none_of(job.decode->refs.begin(), job.decode->refs.end(),
                [](const DecodeReference &ref) { return ref.surface->cpu_busy; });
        });
        if (jobs_.empty())
            return;
        auto job = std::move(jobs_.front());
        jobs_.pop_front();
        VAStatus result = VA_STATUS_SUCCESS;
        if (job.source && job.source->failure != VA_STATUS_SUCCESS)
            result = job.source->failure;
        if (job.decode)
            for (const auto &ref : job.decode->refs)
                if (ref.surface->failure != VA_STATUS_SUCCESS)
                    result = ref.surface->failure;
        lock.unlock();
        std::optional<NvdecH264Result> decoded;
        std::shared_ptr<GemBuffer> output;
        if (result == VA_STATUS_SUCCESS) {
            const auto failed = job.decode ? VA_STATUS_ERROR_DECODING_ERROR
                                           : VA_STATUS_ERROR_OPERATION_FAILED;
            try {
                if (job.decode) {
                    decoded = decode(*job.decode);
                } else {
                    output = job.destination->backing;
                    if (!output || output->poisoned())
                        output = allocate(job.destination->layout);
                    if (job.source->decoded) {
                        const auto region = job.source_region.value_or(
                            VicRect{0, 0, job.source->layout.width - 1, job.source->layout.height - 1});
                        vic_.detile_420(job.source->decoded->pixels, job.source->decoded->layout,
                                       output, job.destination->layout, region);
                    } else {
                        vic_.blit_nv12(job.source->backing, job.source->layout,
                                       output, job.destination->layout, job.source_region);
                    }
                }
            } catch (const std::bad_alloc &) {
                result = VA_STATUS_ERROR_ALLOCATION_FAILED;
            } catch (const std::system_error &error) {
                result = error.code() == std::errc::not_enough_memory
                    ? VA_STATUS_ERROR_ALLOCATION_FAILED : failed;
            } catch (...) {
                result = failed;
            }
        }
        lock.lock();
        if (result == VA_STATUS_SUCCESS) {
            job.destination->decoded = std::move(decoded);
            job.destination->backing = std::move(output);
            job.destination->resident = job.decode ? job.decode->data.picture.id : 0;
            job.destination->failure = VA_STATUS_SUCCESS;
        } else {
            if (job.source && job.source->poisoned())
                job.source->failure = result;
            if (job.decode)
                for (const auto &ref : job.decode->refs)
                    if (ref.surface->poisoned())
                        ref.surface->failure = result;
            job.destination->failure = result;
        }
        if (job.source)
            --job.source->pending;
        if (job.decode)
            for (auto &ref : job.decode->refs)
                --ref.surface->pending;
        --job.destination->pending;
        ready_.notify_all();
        lock.unlock();
        job = {};
        lock.lock();
    }
}

}  // namespace tegra::va
