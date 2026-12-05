#include "drm.hpp"

#include <cerrno>
#include <limits>
#include <stdexcept>
#include <system_error>

#include <sys/ioctl.h>
#include <time.h>

namespace tegra {
namespace {

[[noreturn]] void ioctl_error(const char *operation)
{
    throw std::system_error(errno, std::generic_category(), operation);
}

std::int64_t deadline(std::chrono::nanoseconds timeout)
{
    if (timeout.count() < 0)
        throw std::invalid_argument("negative timeout");
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        ioctl_error("clock_gettime");
    const auto base = static_cast<std::int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
    if (timeout.count() > std::numeric_limits<std::int64_t>::max() - base)
        throw std::overflow_error("syncpoint deadline overflow");
    return base + timeout.count();
}

}  // namespace

Ioctl system_ioctl(int fd)
{
    return [fd](unsigned long request, void *arg) { return ::ioctl(fd, request, arg); };
}

Channel::Channel(const Ioctl &ioctl, std::uint32_t class_id) : ioctl_(ioctl)
{
    channel_.host1x_class = class_id;
    if (ioctl_(DRM_IOCTL_TEGRA_CHANNEL_OPEN, &channel_) < 0)
        ioctl_error("open Tegra channel");
}

Channel::~Channel()
{
    drm_tegra_channel_close close{};
    close.context = channel_.context;
    ioctl_(DRM_IOCTL_TEGRA_CHANNEL_CLOSE, &close);
}

Syncpoint::Syncpoint(const Ioctl &ioctl) : ioctl_(ioctl)
{
    if (ioctl_(DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE, &syncpoint_) < 0)
        ioctl_error("allocate Tegra syncpoint");
}

Syncpoint::~Syncpoint()
{
    drm_tegra_syncpoint_free release{};
    release.id = syncpoint_.id;
    ioctl_(DRM_IOCTL_TEGRA_SYNCPOINT_FREE, &release);
}

bool Syncpoint::wait(std::uint32_t threshold, std::chrono::nanoseconds timeout) const
{
    drm_tegra_syncpoint_wait wait{};
    wait.id = syncpoint_.id;
    wait.threshold = threshold;
    wait.timeout_ns = deadline(timeout);
    for (;;) {
        if (ioctl_(DRM_IOCTL_TEGRA_SYNCPOINT_WAIT, &wait) == 0)
            return true;
        if (errno == ETIMEDOUT || errno == EAGAIN)
            return false;
        if (errno != EINTR)
            ioctl_error("wait for Tegra syncpoint");
    }
}

void Gather::append(std::uint32_t word)
{
    if (words_.size() >= limit_ || words_.size() >= std::numeric_limits<std::uint32_t>::max())
        throw std::length_error("Tegra gather word limit");
    words_.push_back(word);
}

void Gather::address(std::uint32_t word, std::uint32_t mapping, std::uint64_t offset,
                     std::uint32_t shift)
{
    if (mapping == 0 || shift >= 64)
        throw std::invalid_argument("invalid Tegra relocation");
    drm_tegra_submit_buf relocation{};
    relocation.mapping = mapping;
    relocation.reloc.target_offset = offset;
    relocation.reloc.shift = shift;
    const auto previous_length = words_.size();
    append(word);
    relocation.reloc.gather_offset_words = static_cast<std::uint32_t>(previous_length);
    try {
        relocations_.push_back(relocation);
    } catch (...) {
        words_.pop_back();
        throw;
    }
}

}  // namespace tegra
