#pragma once

#if __has_include(<drm/tegra_drm.h>)
#include <drm/tegra_drm.h>
#else
#include <libdrm/tegra_drm.h>
#endif

#include <chrono>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace tegra {

// system_ioctl retains a close-on-exec duplicate of the DRM file.
using Ioctl = std::function<int(unsigned long, void *)>;
Ioctl system_ioctl(int fd);

class Channel {
public:
    Channel(Ioctl ioctl, std::uint32_t class_id);
    ~Channel();
    Channel(const Channel &) = delete;
    Channel &operator=(const Channel &) = delete;

    std::uint32_t id() const { return channel_.context; }
    std::uint32_t version() const { return channel_.version; }
    std::uint32_t capabilities() const { return channel_.capabilities; }

private:
    Ioctl ioctl_;
    drm_tegra_channel_open channel_{};
};

class Syncpoint {
public:
    explicit Syncpoint(Ioctl ioctl);
    ~Syncpoint();
    Syncpoint(const Syncpoint &) = delete;
    Syncpoint &operator=(const Syncpoint &) = delete;

    std::uint32_t id() const { return syncpoint_.id; }
    // A poll or timeout can be followed by another wait on the same threshold.
    bool wait(std::uint32_t threshold, std::chrono::nanoseconds timeout) const;

private:
    Ioctl ioctl_;
    drm_tegra_syncpoint_allocate syncpoint_{};
};

struct BufferRange {
    std::uint32_t mapping;
    std::uint64_t extent;
    std::uint64_t offset;
    std::uint64_t bytes;
};

// Word bounds apply to the complete command stream, including placeholders.
class Gather {
public:
    explicit Gather(std::size_t limit) : limit_(limit) {}
    void append(std::uint32_t word);
    void address(std::uint32_t word, BufferRange range, std::uint32_t shift,
                 std::uint32_t flags = 0);
    const std::vector<std::uint32_t> &words() const { return words_; }
    const std::vector<drm_tegra_submit_buf> &relocations() const { return relocations_; }

private:
    std::size_t limit_;
    std::vector<std::uint32_t> words_;
    std::vector<drm_tegra_submit_buf> relocations_;
};

}  // namespace tegra
