#include "gem.hpp"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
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

// NvMap R36 userspace ABI. An allocation handle can be an NvMap ID;
// GET_FD exports a DMA-buf in either handle mode.
struct NvmapHandle {
    std::uint32_t value, handle;
};

struct NvmapAllocate {
    std::uint32_t handle, heap_mask, flags, align;
    std::int32_t numa_node;
};

constexpr auto nvmap_create = _IOWR('N', 0, NvmapHandle);
constexpr auto nvmap_allocate = _IOW('N', 3, NvmapAllocate);
constexpr auto nvmap_free = _IO('N', 4);
constexpr auto nvmap_export = _IOWR('N', 15, NvmapHandle);
constexpr std::uint32_t nvmap_iovmm = 1U << 30;
constexpr std::uint32_t nvmap_write_combined = 1;
constexpr std::uint32_t nvmap_cacheable = 3;
constexpr std::uint32_t nvmap_zeroed = 1U << 5;
// Published NvBufSurfaceTag_VIDEO_CONVERT, encoded in the upper flag bits.
constexpr std::uint32_t nvmap_video_convert_tag = 0x0f01U << 16;

struct NvmapBuffer {
    const int device = open("/dev/nvmap", O_RDWR | O_CLOEXEC);
    std::uint32_t handle = 0;
    int dma_buf = -1;

    ~NvmapBuffer()
    {
        if (dma_buf >= 0)
            close(dma_buf);
        if (device >= 0) {
            if (handle)
                ::ioctl(device, nvmap_free, static_cast<unsigned long>(handle));
            close(device);
        }
    }
};

bool import_nvmap(const Ioctl &drm, std::size_t size, std::uint32_t &handle, void *&mapping, int &dma_buf,
                  std::uint32_t cache_flags = nvmap_write_combined)
{
    if (size > std::numeric_limits<std::uint32_t>::max())
        return false;
    NvmapBuffer buffer;
    if (buffer.device < 0)
        return false;
    NvmapHandle create{static_cast<std::uint32_t>(size), 0};
    if (::ioctl(buffer.device, nvmap_create, &create) < 0 || !create.handle)
        return false;
    buffer.handle = create.handle;

    NvmapAllocate allocate{buffer.handle, nvmap_iovmm, cache_flags | nvmap_zeroed | nvmap_video_convert_tag, 0, -1};
    if (::ioctl(buffer.device, nvmap_allocate, &allocate) < 0)
        return false;
    NvmapHandle exported{0, buffer.handle};
    if (::ioctl(buffer.device, nvmap_export, &exported) < 0 ||
        exported.value > static_cast<unsigned>(std::numeric_limits<int>::max()))
        return false;
    buffer.dma_buf = static_cast<int>(exported.value);

    drm_prime_handle prime{};
    prime.fd = buffer.dma_buf;
    if (drm(DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) < 0)
        return false;
    // CPU-facing surfaces will be traversed in full. Populate their page
    // tables in the kernel instead of faulting once per 4 KiB on first use.
    const int flags = MAP_SHARED | (cache_flags == nvmap_cacheable ? MAP_POPULATE : 0);
    auto *address = mmap(nullptr, size, PROT_READ | PROT_WRITE, flags, buffer.dma_buf, 0);
    if (address == MAP_FAILED) {
        close_handle(drm, prime.handle);
        return false;
    }
    // The GEM handle, mapping and exported descriptor outlive the NvMap
    // allocator handle. The descriptor brackets CPU access.
    handle = prime.handle;
    mapping = address;
    dma_buf = std::exchange(buffer.dma_buf, -1);
    return true;
}

struct PrimeFd {
    int value;
    ~PrimeFd() { if (value >= 0) close(value); }
};

auto prime_identity(int fd)
{
    struct stat info{};
    if (fstat(fd, &info) < 0)
        fail("identify Tegra DMA-buf");
    return std::pair{static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino)};
}

using DmaBufIdentity = std::pair<std::uint64_t, std::uint64_t>;

class DmaBufAccessRegistry {
public:
    BackingAccess acquire(const DmaBufIdentity &identity, const BackingAccess *preferred = nullptr)
    {
        std::lock_guard lock(mutex_);
        const auto entry = entries_.find(identity);
        if (entry != entries_.end()) {
            if (entry->second.access.poisoned())
                throw std::system_error(std::make_error_code(std::errc::state_not_recoverable),
                                        "use unresolved Tegra DMA-buf");
            if (preferred && !preferred->shares_state(entry->second.access))
                throw std::logic_error("Tegra DMA-buf already has a different access state");
            ++entry->second.owners;
            return entry->second.access;
        }
        if (retired_failures_ == max_retired_failures)
            throw std::system_error(std::make_error_code(std::errc::state_not_recoverable),
                                    "Tegra DMA-buf failure registry is full");
        auto access = preferred ? *preferred : BackingAccess{};
        entries_.emplace(identity, Entry{access, 1});
        return access;
    }

    void release(const DmaBufIdentity &identity)
    {
        std::lock_guard lock(mutex_);
        const auto entry = entries_.find(identity);
        if (--entry->second.owners)
            return;
        // Retain identity and access state, not the DMA-buf allocation.
        if (entry->second.access.poisoned() && retired_failures_ < max_retired_failures)
            ++retired_failures_;
        else
            entries_.erase(entry);
    }

private:
    struct Entry {
        BackingAccess access;
        std::size_t owners;
    };
    static constexpr unsigned max_retired_failures = 256;
    std::mutex mutex_;
    std::map<DmaBufIdentity, Entry> entries_;
    unsigned retired_failures_ = 0;
};

DmaBufAccessRegistry &dma_buf_access()
{
    static DmaBufAccessRegistry registry;
    return registry;
}

int sync_cpu(int fd, std::uint64_t flags) noexcept
{
    dma_buf_sync sync{flags};
    int result;
    do {
        result = ::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    } while (result < 0 && (errno == EINTR || errno == EAGAIN));
    return result;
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
    : fd_(fcntl(fd, F_DUPFD_CLOEXEC, 0)), ioctl_(std::move(transport)), allow_nvmap_(!ioctl_)
{
    if (fd_ < 0)
        fail("duplicate libva DRM device");
    verify_device();
}

std::shared_ptr<DrmDevice> DrmDevice::from_libva_fd(int fd)
{
    // Linux 6.10 added F_DUPFD_QUERY. Older libc headers may omit it.
#ifdef F_DUPFD_QUERY
    constexpr int same_file = F_DUPFD_QUERY;
#else
    constexpr int same_file = 1027;
#endif
    const auto reopen = [fd] {
        const auto path = "/proc/self/fd/" + std::to_string(fd);
        return std::make_shared<DrmDevice>(path.c_str());
    };
    if (fcntl(fd, same_file, fd) != 1)
        return reopen();

    static std::mutex mutex;
    static std::vector<std::weak_ptr<DrmDevice>> devices;
    std::lock_guard lock(mutex);
    devices.erase(std::remove_if(devices.begin(), devices.end(), [](const auto &device) {
        return device.expired();
    }), devices.end());
    for (const auto &device : devices) {
        if (auto existing = device.lock()) {
            const int match = fcntl(fd, same_file, existing->fd_);
            if (match == 1)
                return existing;
            if (match < 0)
                return reopen();
        }
    }
    auto device = std::make_shared<DrmDevice>(fd, Ioctl{});
    devices.push_back(device);
    return device;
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

GemBuffer::GemBuffer(std::shared_ptr<const DrmDevice> device, std::size_t size, Usage usage)
    : device_(std::move(device)), size_(size)
{
    if (size_ == 0)
        throw std::invalid_argument("empty GEM buffer");
    const auto &ioctl = device_->ioctl();
    // CPU readbacks and staging copies benefit from a cacheable mapping.
    // NvMap DMA-buf synchronization brackets cacheable CPU access.
    if (usage == Usage::cpu_read && device_->allow_nvmap_ &&
        import_nvmap(ioctl, size_, handle_, mapping_, dma_buf_, nvmap_cacheable)) {
        cacheable_cpu_mapping_ = true;
        return;
    }
    // The IOMMU gives page-backed buffers a contiguous engine address.
    // Use native GEM when NvMap is unavailable on this device.
    if (device_->allow_nvmap_ && import_nvmap(ioctl, size_, handle_, mapping_, dma_buf_))
        return;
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

GemBuffer::GemBuffer(std::shared_ptr<const DrmDevice> device, std::size_t size, ImportTag)
    : device_(std::move(device)), size_(size) {}

std::shared_ptr<GemBuffer> GemBuffer::import_dma_buf(std::shared_ptr<const DrmDevice> device, int fd,
                                                        std::size_t minimum_size)
{
    PrimeFd owned{fcntl(fd, F_DUPFD_CLOEXEC, 0)};
    if (owned.value < 0)
        fail("duplicate Tegra DMA-buf");
    const auto identity = tegra::prime_identity(owned.value);
    const auto size = lseek(owned.value, 0, SEEK_END);
    if (size <= 0 || static_cast<std::uint64_t>(size) > std::numeric_limits<std::size_t>::max() ||
        static_cast<std::uint64_t>(size) < minimum_size)
        throw std::invalid_argument("invalid Tegra DMA-buf size");

    auto imported = std::shared_ptr<GemBuffer>(new GemBuffer(device, size, ImportTag{}));
    std::unique_lock lock(device->prime_mutex_);
    for (;;) {
        const auto entry = device->prime_buffers_.find(identity);
        if (entry == device->prime_buffers_.end())
            break;
        if (auto existing = entry->second.lock()) {
            // Drop the registry lock before testing the referenced backing.
            lock.unlock();
            if (existing->poisoned())
                throw std::system_error(std::make_error_code(std::errc::state_not_recoverable),
                                        "use unresolved Tegra DMA-buf");
            return existing;
        }
        // The last owner has started retiring. Keep imports serialized
        // with its GEM close, even after the weak reference expires.
        device->prime_retired_.wait(lock);
    }
    imported->access_ = dma_buf_access().acquire(identity);
    imported->prime_identity_ = identity;
    const auto entry = device->prime_buffers_.emplace(identity, imported).first;
    const auto &ioctl = device->ioctl();
    drm_prime_handle prime{};
    prime.fd = owned.value;
    if (ioctl(DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) < 0) {
        const auto error = errno;
        device->prime_buffers_.erase(entry);
        throw std::system_error(error, std::generic_category(), "import Tegra DMA-buf");
    }
    auto *mapping = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, owned.value, 0);
    if (mapping == MAP_FAILED) {
        const auto error = errno;
        close_handle(ioctl, prime.handle);
        device->prime_buffers_.erase(entry);
        throw std::system_error(error, std::generic_category(), "map Tegra DMA-buf");
    }

    imported->mapping_ = mapping;
    imported->handle_ = prime.handle;
    imported->dma_buf_ = std::exchange(owned.value, -1);
    return imported;
}

int GemBuffer::export_dma_buf()
{
    const auto use = access_.reserve();
    PrimeFd exported{-1};
    if (dma_buf_ < 0) {
        drm_prime_handle prime{};
        prime.handle = handle_;
        prime.flags = DRM_CLOEXEC | DRM_RDWR;
        if (device_->ioctl()(DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) < 0)
            fail("export Tegra GEM DMA-buf");
        exported.value = prime.fd;
    }
    const auto fd = dma_buf_ >= 0 ? dma_buf_ : exported.value;
    const auto identity = tegra::prime_identity(fd);
    PrimeFd caller{fcntl(fd, F_DUPFD_CLOEXEC, 0)};
    if (caller.value < 0)
        fail("duplicate exported Tegra DMA-buf");
    const auto self = shared_from_this();
    std::lock_guard lock(device_->prime_mutex_);
    const auto [entry, inserted] = device_->prime_buffers_.try_emplace(identity, self);
    if (!inserted && (entry->second.owner_before(self) || self.owner_before(entry->second)))
        throw std::logic_error("Tegra GEM DMA-buf already has an alias owner");
    if (inserted) {
        try {
            dma_buf_access().acquire(identity, &access_);
        } catch (...) {
            device_->prime_buffers_.erase(entry);
            throw;
        }
        prime_identity_ = identity;
    }
    if (dma_buf_ < 0)
        dma_buf_ = std::exchange(exported.value, -1);
    return std::exchange(caller.value, -1);
}

GemBuffer::~GemBuffer()
{
    if (mapping_)
        munmap(mapping_, size_);
    if (handle_) {
        if (prime_identity_) {
            {
                std::lock_guard lock(device_->prime_mutex_);
                close_handle(device_->ioctl(), handle_);
                device_->prime_buffers_.erase(*prime_identity_);
            }
            device_->prime_retired_.notify_all();
        } else {
            close_handle(device_->ioctl(), handle_);
        }
    }
    if (prime_identity_)
        dma_buf_access().release(*prime_identity_);
    if (dma_buf_ >= 0)
        close(dma_buf_);
}

GemBuffer::CpuMap::CpuMap(std::shared_ptr<GemBuffer> buffer, CpuAccess access)
    : buffer_(std::move(buffer)), reservation_(buffer_->access_.reserve()),
      sync_direction_(access == CpuAccess::read ? DMA_BUF_SYNC_READ :
                      access == CpuAccess::write ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_RW)
{
    if (buffer_->dma_buf_ >= 0 && sync_cpu(buffer_->dma_buf_, DMA_BUF_SYNC_START | sync_direction_) < 0)
        fail("begin Tegra DMA-buf CPU access");
}

int GemBuffer::CpuMap::end() noexcept
{
    if (!buffer_)
        return 0;
    int error = 0;
    if (buffer_->dma_buf_ >= 0 && sync_cpu(buffer_->dma_buf_, DMA_BUF_SYNC_END | sync_direction_) < 0) {
        error = errno;
        reservation_->poison();
    }
    reservation_.reset();
    buffer_.reset();
    return error;
}

void GemBuffer::CpuMap::finish()
{
    if (const int error = end())
        throw std::system_error(error, std::generic_category(), "end Tegra DMA-buf CPU access");
}

GemBuffer::CpuMap::~CpuMap()
{
    end();
}

CodecPlacement::~CodecPlacement()
{
    if (lease_fd_ >= 0)
        close(lease_fd_);
}

namespace {
int claim_codec_slot(int fd, off_t first_byte)
{
    // Consecutive bytes alternate between the two engines. The OS releases
    // an OFD lock at the last close, including on unexpected process exit.
    for (int slot = 0; fd >= 0 && slot < 64; ++slot) {
        struct flock lock{};
        lock.l_type = F_WRLCK;
        lock.l_whence = SEEK_SET;
        lock.l_start = first_byte + slot;
        lock.l_len = 1;
        int result;
        do {
            result = fcntl(fd, F_OFD_SETLK, &lock);
        } while (result < 0 && errno == EINTR);
        if (result == 0)
            return slot;
        if (errno != EACCES && errno != EAGAIN)
            break;
    }
    return -1;
}

bool codec_channel_compatible(const EngineChannel &engine)
{
    const auto &channel = engine.channel();
    return channel.version() == 0x19 && (channel.capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT);
}
} // namespace

std::shared_ptr<EngineChannel> EngineChannel::open_nvenc(const std::shared_ptr<const DrmDevice> &device,
                                                         std::shared_ptr<CodecPlacement> placement)
{
    return open_codec(device, std::move(placement), CodecEngine::encode);
}

std::shared_ptr<EngineChannel> EngineChannel::open_nvdec(const std::shared_ptr<const DrmDevice> &device,
                                                         std::shared_ptr<CodecPlacement> placement)
{
    return open_codec(device, std::move(placement), CodecEngine::decode);
}

std::shared_ptr<EngineChannel> EngineChannel::open_codec(const std::shared_ptr<const DrmDevice> &device,
                                                         std::shared_ptr<CodecPlacement> placement, CodecEngine type)
{
    const bool encode = type == CodecEngine::encode;
    const unsigned primary = encode ? 0x21 : 0xf0;
    const unsigned secondary = encode ? 0x22 : 0xf5;
    const off_t first_byte = encode ? 0x4e56454e0000LL : 0x4e5644450000LL; // "NVEN", "NVDE"
    if (!placement)
        placement = std::make_shared<CodecPlacement>();
    std::lock_guard lock(placement->mutex_);
    std::shared_ptr<EngineChannel> channel;
    PrimeFd lease{-1};
    unsigned engine = placement->engine_;
    if (engine && (placement->device_.lock() != device || (engine != primary && engine != secondary)))
        throw std::invalid_argument("placement belongs to another codec engine or device");
    if (!engine) {
        // dup() would share lock ownership among sessions on the same display.
        const auto path = "/proc/self/fd/" + std::to_string(device->fd_);
        lease.value = open(path.c_str(), O_RDWR | O_CLOEXEC);
        const int slot = claim_codec_slot(lease.value, first_byte);
        engine = primary;
        if (slot >= 0 && slot % 2) {
            try {
                channel = std::make_shared<EngineChannel>(device, secondary);
            } catch (const std::system_error &e) {
                const int err = e.code().value();
                if (err != ENODEV && err != EINVAL && err != ENOENT && err != ENXIO && err != EOPNOTSUPP)
                    throw;
            }
            if (channel && codec_channel_compatible(*channel))
                engine = secondary;
            else
                channel.reset();
        }
        if (lease.value >= 0 && (slot < 0 || (slot % 2 && engine == primary)))
            close(std::exchange(lease.value, -1));
    }
    if (!channel)
        channel = std::make_shared<EngineChannel>(device, engine);
    if (!codec_channel_compatible(*channel))
        throw std::invalid_argument("codec channel does not match the qualified Xavier ABI");
    if (!placement->engine_) {
        placement->engine_ = engine;
        placement->device_ = device;
        placement->lease_fd_ = std::exchange(lease.value, -1);
    }
    channel->placement_ = placement;
    return channel;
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
    // Internal command and status mappings may be reused across jobs.
    if (buffer_->poisoned())
        throw std::system_error(std::make_error_code(std::errc::state_not_recoverable),
                                "use unresolved Tegra channel mapping");
    return {mapping_, buffer_->size(), offset, bytes};
}

}  // namespace tegra
