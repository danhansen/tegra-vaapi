#pragma once

#include "drm.hpp"

#include <cstddef>
#include <memory>

namespace tegra {

class DrmDevice {
public:
    explicit DrmDevice(const char *path);
    ~DrmDevice();
    DrmDevice(const DrmDevice &) = delete;
    DrmDevice &operator=(const DrmDevice &) = delete;

    const Ioctl &ioctl() const { return ioctl_; }

private:
    friend class GemBuffer;
    int fd_ = -1;
    Ioctl ioctl_;
};

class GemBuffer {
public:
    GemBuffer(std::shared_ptr<const DrmDevice> device, std::size_t size);
    ~GemBuffer();
    GemBuffer(const GemBuffer &) = delete;
    GemBuffer &operator=(const GemBuffer &) = delete;

    std::byte *data() { return static_cast<std::byte *>(mapping_); }
    const std::byte *data() const { return static_cast<const std::byte *>(mapping_); }
    std::size_t size() const { return size_; }

private:
    friend class ChannelMapping;
    std::shared_ptr<const DrmDevice> device_;
    std::size_t size_;
    std::uint32_t handle_ = 0;
    void *mapping_ = nullptr;
};

class EngineChannel {
public:
    EngineChannel(std::shared_ptr<const DrmDevice> device, std::uint32_t class_id);

    const DrmDevice &device() const { return *device_; }
    const Channel &channel() const { return channel_; }

private:
    std::shared_ptr<const DrmDevice> device_;
    Channel channel_;
};

class ChannelMapping {
public:
    ChannelMapping(std::shared_ptr<const EngineChannel> channel, std::shared_ptr<GemBuffer> buffer,
                   std::uint32_t permissions);
    ~ChannelMapping();
    ChannelMapping(const ChannelMapping &) = delete;
    ChannelMapping &operator=(const ChannelMapping &) = delete;

    BufferRange range(std::uint64_t offset, std::uint64_t bytes) const;

private:
    std::shared_ptr<const EngineChannel> channel_;
    std::shared_ptr<GemBuffer> buffer_;
    std::uint32_t mapping_ = 0;
};

}  // namespace tegra
