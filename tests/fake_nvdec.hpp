#pragma once

#include "gem.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>

#include <sys/mman.h>
#include <unistd.h>

#define CHECK(expression) do { if (!(expression)) std::abort(); } while (false)

namespace tegra::test {

enum class Outcome { success, failed_submit, timeout, no_status, macroblock_error, statistics_only };

class FakeDrm {
public:
    FakeDrm() : fd_(memfd_create("tegra-drm-test", MFD_CLOEXEC)) { CHECK(fd_ >= 0); }
    ~FakeDrm() { close(fd_); }

    std::shared_ptr<tegra::DrmDevice> device()
    {
        return std::make_shared<tegra::DrmDevice>(fd_, [this](auto request, auto *args) {
            return ioctl(request, args);
        });
    }

    bool last_job_mapped() const
    {
        std::lock_guard lock(mutex_);
        for (const auto mapping : submitted_mappings_)
            if (!mappings_.count(mapping))
                return false;
        return !submitted_mappings_.empty();
    }

    bool empty() const
    {
        std::lock_guard lock(mutex_);
        return mappings_.empty() && buffers_.empty() && channels_.empty() && syncpoints_.empty();
    }

    void hold_wait(unsigned submission)
    {
        std::lock_guard lock(mutex_);
        held_ = submission;
        paused_ = false;
    }

    void await_held_wait()
    {
        std::unique_lock lock(mutex_);
        CHECK(condition_.wait_for(lock, std::chrono::seconds(5), [&] { return paused_; }));
    }

    void release_wait()
    {
        std::lock_guard lock(mutex_);
        held_ = 0;
        condition_.notify_all();
    }

    std::atomic<Outcome> outcome{Outcome::success};
    std::atomic<unsigned> submits{0}, waits{0}, nvdec_submits{0}, vic_submits{0};

private:
    int ioctl(unsigned long request, void *data)
    {
        std::unique_lock lock(mutex_);
        switch (request) {
        case DRM_IOCTL_VERSION:
            std::memcpy(static_cast<drm_version *>(data)->name, "tegra", sizeof("tegra"));
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_OPEN: {
            auto &value = *static_cast<drm_tegra_channel_open *>(data);
            CHECK(value.host1x_class == 0xf0 || value.host1x_class == 0x21 || value.host1x_class == 0x5d);
            value.context = ++next_channel_;
            channels_[value.context] = value.host1x_class;
            value.version = 0x19;
            value.capabilities = DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT;
            return 0;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_CLOSE: {
            const auto context = static_cast<drm_tegra_channel_close *>(data)->context;
            for (const auto &record : mappings_)
                CHECK(record.second.context != context);
            CHECK(channels_.erase(context) == 1);
            return 0;
        }
        case DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE: {
            const auto id = ++next_syncpoint_;
            syncpoints_.emplace(id, Submission{});
            static_cast<drm_tegra_syncpoint_allocate *>(data)->id = id;
            return 0;
        }
        case DRM_IOCTL_TEGRA_SYNCPOINT_FREE:
            CHECK(syncpoints_.erase(static_cast<drm_tegra_syncpoint_free *>(data)->id) == 1);
            return 0;
        case DRM_IOCTL_TEGRA_GEM_CREATE: {
            // memfd supplies actual shared CPU mappings. Only the DRM
            // commands and firmware report are simulated.
            constexpr std::size_t granule = 65536;
            auto &value = *static_cast<drm_tegra_gem_create *>(data);
            value.handle = ++next_handle_;
            buffers_[value.handle] = next_offset_;
            next_offset_ += (value.size + granule - 1) & ~(granule - 1);
            CHECK(ftruncate(fd_, next_offset_) == 0);
            return 0;
        }
        case DRM_IOCTL_TEGRA_GEM_MMAP: {
            auto &value = *static_cast<drm_tegra_gem_mmap *>(data);
            value.offset = buffers_.at(value.handle);
            return 0;
        }
        case DRM_IOCTL_GEM_CLOSE:
            CHECK(buffers_.erase(static_cast<drm_gem_close *>(data)->handle) == 1);
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_MAP: {
            auto &value = *static_cast<drm_tegra_channel_map *>(data);
            CHECK(channels_.count(value.context));
            value.mapping = ++next_mapping_;
            mappings_[value.mapping] = {value.context, buffers_.at(value.handle)};
            return 0;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_UNMAP:
            CHECK(mappings_.erase(static_cast<drm_tegra_channel_unmap *>(data)->mapping) == 1);
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_SUBMIT:
            return submit(*static_cast<drm_tegra_channel_submit *>(data));
        case DRM_IOCTL_TEGRA_SYNCPOINT_WAIT: {
            auto &value = *static_cast<drm_tegra_syncpoint_wait *>(data);
            const auto submission = syncpoints_.at(value.id);
            CHECK(submission.index && value.threshold == submission.index);
            ++waits;
            if (held_ == submission.index) {
                paused_ = true;
                condition_.notify_all();
                CHECK(condition_.wait_for(lock, std::chrono::seconds(5), [&] { return held_ == 0; }));
            }
            if (submission.outcome == Outcome::timeout) {
                errno = ETIMEDOUT;
                return -1;
            }
            value.value = value.threshold;
            return 0;
        }
        }
        std::abort();
    }

    int submit(drm_tegra_channel_submit &job)
    {
        const auto engine = channels_.at(job.context);
        const auto mode = outcome.load();
        CHECK(job.num_cmds == 1 && job.syncpt.increments == 1);
        const auto index_of_job = ++submits;
        if (engine == 0x5d)
            ++vic_submits;
        else {
            CHECK(engine == 0xf0);
            ++nvdec_submits;
        }
        syncpoints_.at(job.syncpt.id) = {index_of_job, mode};
        const auto *words = reinterpret_cast<const std::uint32_t *>(job.gather_data_ptr);
        const auto *relocs = reinterpret_cast<const drm_tegra_submit_buf *>(job.bufs_ptr);
        submitted_mappings_.clear();
        off_t status = -1;
        for (unsigned i = 0; i < job.num_bufs; ++i) {
            const auto &reloc = relocs[i];
            submitted_mappings_.push_back(reloc.mapping);
            const auto index = reloc.reloc.gather_offset_words;
            CHECK(index > 0 && index < job.gather_data_words);
            if (words[index - 1] == 0x424 / 4)
                status = mappings_.at(reloc.mapping).offset + reloc.reloc.target_offset;
            CHECK(mappings_.at(reloc.mapping).context == job.context);
        }
        if (mode == Outcome::failed_submit) {
            // The kernel may already have accepted the job when copying
            // the returned threshold back to userspace fails.
            errno = EFAULT;
            return -1;
        }
        job.syncpt.value = index_of_job;
        if (engine == 0x5d)
            return 0;
        CHECK(status >= 0);
        if (mode == Outcome::success || mode == Outcome::macroblock_error ||
            mode == Outcome::statistics_only) {
            std::array<unsigned char, 64> report{};
            if (mode == Outcome::statistics_only) {
                report[24] = 1;
            } else {
                report[0] = 300 & 255;
                report[1] = 300 >> 8;
                report[4] = mode == Outcome::macroblock_error ? 1 : 0;
                report[8] = 1;
                report[16] = 1200 & 255;
                report[17] = 1200 >> 8;
            }
            CHECK(pwrite(fd_, report.data(), report.size(), status) == static_cast<ssize_t>(report.size()));
        }
        return 0;
    }

    struct Submission {
        unsigned index = 0;
        Outcome outcome = Outcome::success;
    };

    struct Mapping {
        std::uint32_t context;
        off_t offset;
    };

    int fd_;
    off_t next_offset_ = 0;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    unsigned held_ = 0;
    bool paused_ = false;
    std::uint32_t next_handle_ = 0, next_mapping_ = 0, next_channel_ = 0, next_syncpoint_ = 6;
    std::map<std::uint32_t, off_t> buffers_;
    std::map<std::uint32_t, Mapping> mappings_;
    std::map<std::uint32_t, unsigned> channels_;
    std::map<std::uint32_t, Submission> syncpoints_;
    std::vector<std::uint32_t> submitted_mappings_;
};

class BitWriter {
public:
    void push(unsigned value, unsigned bits)
    {
        while (bits--) {
            if (!position_)
                bytes.push_back(std::byte{0});
            bytes.back() |= static_cast<std::byte>(((value >> bits) & 1) << (7 - position_));
            position_ = (position_ + 1) % 8;
        }
    }

    std::vector<std::byte> bytes;

private:
    unsigned position_ = 0;
};

inline std::vector<std::byte> vp9_packet(bool key, unsigned reference = 0,
                                        unsigned refresh = 1, bool visible = true)
{
    BitWriter out;
    out.push((key ? 0x80 : 0x84) | (visible ? 2 : 0), 8); // Profile 0.
    if (key) {
        out.push(0x498342, 24);
        out.push(0, 4);
        out.push(319, 16);
        out.push(239, 16);
    } else {
        if (!visible)
            out.push(0, 1); // Hidden inter, rather than intra-only.
        out.push(0, 2); // No context reset.
        out.push(refresh, 8);
        for (unsigned i = 0; i < 3; ++i)
            out.push(reference << 1, 4); // All three active references alias one slot.
        out.push(1, 1); // Use LAST dimensions.
    }
    out.push(0, 1); // Default render size.
    if (!key)
        out.push(1, 2); // No high precision, switchable filter.
    out.push(3, 2); // Refresh, frame-parallel.
    out.push(0, 2 + 6 + 3 + 1); // Context zero and filter disabled.
    out.push(40, 8);
    out.push(0, 3 + 1 + 1); // Quantizer deltas, segmentation, tile rows.
    out.push(16, 16);
    out.bytes.resize(out.bytes.size() + 16);
    out.bytes.push_back(std::byte{0x80}); // Tile payload is opaque to the test transport.
    return out.bytes;
}

}  // namespace tegra::test
