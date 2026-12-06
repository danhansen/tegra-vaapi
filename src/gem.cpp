#include "gem.hpp"

#include <cerrno>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace tegra {
namespace {

[[noreturn]] void fail(const char *operation)
{
    throw std::system_error(errno, std::generic_category(), operation);
}

void close_handle(const Ioctl &ioctl, std::uint32_t handle)
{
    drm_gem_close close{};
    close.handle = handle;
    ioctl(DRM_IOCTL_GEM_CLOSE, &close);
}
}

DrmDevice::DrmDevice(const char *path)
{
    fd_ = open(path, O_RDWR | O_CLOEXEC);
    if (fd_ < 0)
        fail("open Tegra DRM device");
    verify_device();
}

DrmDevice::DrmDevice(int fd, Ioctl transport)
    : fd_(fcntl(fd, F_DUPFD_CLOEXEC, 0)), ioctl_(std::move(transport))
{
    if (fd_ < 0)
        fail("duplicate libva DRM device");
    verify_device();
}

void DrmDevice::verify_device()
{
    try {
        if (!ioctl_)
            ioctl_ = system_ioctl(fd_);
        char name[32]{};
        drm_version version{};
        version.name = name;
        version.name_len = sizeof(name) - 1;
        if (ioctl_(DRM_IOCTL_VERSION, &version) < 0)
            fail("query DRM version");
        if (std::string_view(name) != "tegra")
            throw std::invalid_argument("device is not Tegra DRM");
    } catch (...) {
        close(fd_);
        throw;
    }
}

DrmDevice::~DrmDevice()
{
    close(fd_);
}

GemBuffer::GemBuffer(std::shared_ptr<const DrmDevice> device, std::size_t size)
    : device_(std::move(device)), size_(size)
{
    if (size_ == 0)
        throw std::invalid_argument("empty GEM buffer");
    const auto &ioctl = device_->ioctl();
    drm_tegra_gem_create create{};
    create.size = size_;
    if (ioctl(DRM_IOCTL_TEGRA_GEM_CREATE, &create) < 0) {
        const int error = errno;
        throw std::system_error(error, std::generic_category(),
                                "create Tegra GEM buffer (" + std::to_string(size_) + " bytes)");
    }
    handle_ = create.handle;
    try {
        drm_tegra_gem_mmap map{};
        map.handle = handle_;
        if (ioctl(DRM_IOCTL_TEGRA_GEM_MMAP, &map) < 0)
            fail("get Tegra GEM mmap offset");
        if (map.offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()))
            throw std::overflow_error("GEM mapping offset");
        mapping_ = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED,
                        device_->fd_, static_cast<off_t>(map.offset));
        if (mapping_ == MAP_FAILED)
            fail("map Tegra GEM buffer");
    } catch (...) {
        close_handle(ioctl, handle_);
        throw;
    }
}

GemBuffer::~GemBuffer()
{
    munmap(mapping_, size_);
    close_handle(device_->ioctl(), handle_);
}

EngineChannel::EngineChannel(std::shared_ptr<const DrmDevice> device, std::uint32_t class_id)
    : device_(std::move(device)), channel_(device_->ioctl(), class_id) {}

ChannelMapping::ChannelMapping(std::shared_ptr<const EngineChannel> channel,
                               std::shared_ptr<GemBuffer> buffer, std::uint32_t permissions)
    : channel_(std::move(channel)), buffer_(std::move(buffer))
{
    if (&channel_->device() != buffer_->device_.get())
        throw std::invalid_argument("GEM and channel belong to different DRM files");
    if (!permissions || (permissions & ~DRM_TEGRA_CHANNEL_MAP_READ_WRITE) != 0)
        throw std::invalid_argument("invalid Tegra mapping permissions");
    drm_tegra_channel_map map{};
    map.context = channel_->channel().id();
    map.handle = buffer_->handle_;
    map.flags = permissions;
    if (channel_->device().ioctl()(DRM_IOCTL_TEGRA_CHANNEL_MAP, &map) < 0)
        fail("map GEM buffer into Tegra channel");
    mapping_ = map.mapping;
}

ChannelMapping::~ChannelMapping()
{
    drm_tegra_channel_unmap unmap{};
    unmap.context = channel_->channel().id();
    unmap.mapping = mapping_;
    channel_->device().ioctl()(DRM_IOCTL_TEGRA_CHANNEL_UNMAP, &unmap);
}

BufferRange ChannelMapping::range(std::uint64_t offset, std::uint64_t bytes) const
{
    return {mapping_, buffer_->size(), offset, bytes};
}

}  // namespace tegra
