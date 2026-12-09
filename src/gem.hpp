#pragma once

#include "backing.hpp"
#include "drm.hpp"

#include <condition_variable>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace tegra {

class GemBuffer;

class DrmDevice {
public:
    explicit DrmDevice(const char *path);
    // A supplied transport can simulate ioctls while fd backs the CPU maps.
    explicit DrmDevice(int fd, Ioctl transport);
    static std::shared_ptr<DrmDevice> from_libva_fd(int fd);
    ~DrmDevice();
    DrmDevice(const DrmDevice &) = delete;
    DrmDevice &operator=(const DrmDevice &) = delete;

    const Ioctl &ioctl() const { return ioctl_; }

private:
    friend class GemBuffer;
    friend class EngineChannel;
    void verify_device();
    int fd_ = -1;
    Ioctl ioctl_;
    const bool allow_nvmap_ = true;

    using PrimeIdentity = std::pair<std::uint64_t, std::uint64_t>;
    mutable std::mutex prime_mutex_;
    mutable std::condition_variable prime_retired_;
    mutable std::map<PrimeIdentity, std::weak_ptr<GemBuffer>> prime_buffers_;
};

class GemBuffer : public std::enable_shared_from_this<GemBuffer> {
public:
    enum class Usage { general, cpu_read };
    enum class CpuAccess { read, write, read_write };
    GemBuffer(std::shared_ptr<const DrmDevice> device, std::size_t size, Usage usage = Usage::general);
    ~GemBuffer();
    GemBuffer(const GemBuffer &) = delete;
    GemBuffer &operator=(const GemBuffer &) = delete;

    class CpuMap {
    public:
        CpuMap(CpuMap &&) noexcept = default;
        CpuMap &operator=(CpuMap &&) = delete;
        ~CpuMap();

        std::byte *data() const { return static_cast<std::byte *>(buffer_->mapping_); }
        void finish();

    private:
        friend class GemBuffer;
        CpuMap(std::shared_ptr<GemBuffer> buffer, CpuAccess access);
        int end() noexcept;

        std::shared_ptr<GemBuffer> buffer_;
        std::optional<BackingAccess::Reservation> reservation_;
        std::uint64_t sync_direction_;
    };

    bool poisoned() const { return access_.poisoned(); }
    bool cacheable_cpu_mapping() const { return cacheable_cpu_mapping_; }
    CpuMap map_cpu(CpuAccess access = CpuAccess::read_write) { return CpuMap(shared_from_this(), access); }
    std::size_t size() const { return size_; }
    static std::shared_ptr<GemBuffer> import_dma_buf(std::shared_ptr<const DrmDevice> device, int fd,
                                                       std::size_t minimum_size = 0);
    // Returns a new close-on-exec descriptor owned by the caller.
    int export_dma_buf();

private:
    struct ImportTag {};
    GemBuffer(std::shared_ptr<const DrmDevice> device, std::size_t size, ImportTag);
    friend class ChannelMapping;
    friend class Vic42;
    friend class NvdecH264;
    friend class NvdecHevc;
    friend class NvdecMpeg2;
    friend class NvdecVp8;
    friend class NvdecVp9;
    friend class NvencH264;
    friend class NvencHevc;
    friend class NvencVp9;
    friend class NvjpgEncoder;
    std::shared_ptr<const DrmDevice> device_;
    std::size_t size_;
    std::uint32_t handle_ = 0;
    int dma_buf_ = -1;
    void *mapping_ = nullptr;
    BackingAccess access_;
    bool cacheable_cpu_mapping_ = false;
    std::optional<DrmDevice::PrimeIdentity> prime_identity_;
};

// A codec session retains its placement across IDRs and workspace resets.
class CodecPlacement {
public:
    CodecPlacement() = default;
    ~CodecPlacement();
    CodecPlacement(const CodecPlacement &) = delete;
    CodecPlacement &operator=(const CodecPlacement &) = delete;
private:
    friend class EngineChannel;
    std::mutex mutex_;
    std::weak_ptr<const DrmDevice> device_;
    unsigned engine_ = 0;
    int lease_fd_ = -1;
};

class EngineChannel {
public:
    static std::shared_ptr<EngineChannel> open_nvenc(const std::shared_ptr<const DrmDevice> &device,
                                                     std::shared_ptr<CodecPlacement> placement = {});
    static std::shared_ptr<EngineChannel> open_nvdec(const std::shared_ptr<const DrmDevice> &device,
                                                     std::shared_ptr<CodecPlacement> placement = {});
    EngineChannel(std::shared_ptr<const DrmDevice> device, std::uint32_t class_id);

    const DrmDevice &device() const { return *device_; }
    const Channel &channel() const { return channel_; }

private:
    enum class CodecEngine { encode, decode };
    static std::shared_ptr<EngineChannel> open_codec(const std::shared_ptr<const DrmDevice> &device,
                                                     std::shared_ptr<CodecPlacement> placement, CodecEngine type);
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<CodecPlacement> placement_;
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
