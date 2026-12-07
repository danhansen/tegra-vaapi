#include "drm.hpp"
#include "gem.hpp"

#include <cerrno>
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include <stdexcept>
#include <system_error>
#include <vector>

#include <linux/dma-buf.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) std::abort(); } while (false)

namespace {
bool fail_end = false;
unsigned sync_starts = 0, sync_ends = 0;
}

extern "C" int __wrap_ioctl(int, unsigned long request, ...)
{
    CHECK(request == DMA_BUF_IOCTL_SYNC);
    va_list args;
    va_start(args, request);
    const auto *sync = va_arg(args, struct dma_buf_sync *);
    va_end(args);
    if (sync->flags & DMA_BUF_SYNC_END) {
        ++sync_ends;
        if (fail_end) {
            errno = EIO;
            return -1;
        }
    } else {
        ++sync_starts;
    }
    return 0;
}

namespace {
void check_cpu_handoff()
{
    const int fd = memfd_create("tegra-cpu-handoff", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, 4096) == 0);
    unsigned imports = 0, closes = 0;
    const tegra::Ioctl fake = [&](unsigned long request, void *arg) {
        switch (request) {
        case DRM_IOCTL_VERSION:
            std::memcpy(static_cast<drm_version *>(arg)->name, "tegra", 5);
            return 0;
        case DRM_IOCTL_PRIME_FD_TO_HANDLE:
            ++imports;
            static_cast<drm_prime_handle *>(arg)->handle = 9;
            return 0;
        case DRM_IOCTL_GEM_CLOSE:
            CHECK(static_cast<drm_gem_close *>(arg)->handle == 9);
            ++closes;
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_OPEN:
            static_cast<drm_tegra_channel_open *>(arg)->context = 3;
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_MAP:
            static_cast<drm_tegra_channel_map *>(arg)->mapping = 4;
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_UNMAP:
        case DRM_IOCTL_TEGRA_CHANNEL_CLOSE:
            return 0;
        }
        std::abort();
    };
    const int peer_fd = memfd_create("tegra-peer-drm-file", MFD_CLOEXEC);
    CHECK(peer_fd >= 0);
    const auto device = std::make_shared<tegra::DrmDevice>(fd, fake);
    const auto peer = std::make_shared<tegra::DrmDevice>(peer_fd, fake);
    close(peer_fd);
    const auto channel = std::make_shared<tegra::EngineChannel>(device, 0x5d);
    {
        const auto buffer = tegra::GemBuffer::import_dma_buf(device, fd);
        const auto alias = tegra::GemBuffer::import_dma_buf(peer, fd);
        CHECK(buffer != alias && imports == 2);
        const tegra::ChannelMapping mapping(channel, buffer, DRM_TEGRA_CHANNEL_MAP_READ);
        auto write = buffer->map_cpu();
        try {
            alias->map_cpu();
            std::abort();
        } catch (const std::system_error &error) {
            CHECK(error.code() == std::errc::device_or_resource_busy);
        }
        write.data()[0] = std::byte{1};
        write.finish();
        write.finish();
        CHECK(sync_starts == 1 && sync_ends == 1);
        CHECK(mapping.range(0, 4096).mapping == 4);

        fail_end = true;
        try {
            auto failed = buffer->map_cpu();
            failed.finish();
            std::abort();
        } catch (const std::system_error &error) {
            CHECK(error.code().value() == EIO);
        }
        CHECK(buffer->poisoned() && alias->poisoned() && sync_starts == 2 && sync_ends == 2);
        try {
            mapping.range(0, 4096);
            std::abort();
        } catch (const std::system_error &error) {
            CHECK(error.code() == std::errc::state_not_recoverable);
        }
    }
    CHECK(closes == 2);
    for (const auto &render : {device, peer}) {
        try {
            tegra::GemBuffer::import_dma_buf(render, fd);
            std::abort();
        } catch (const std::system_error &error) {
            CHECK(error.code() == std::errc::state_not_recoverable);
        }
    }
    CHECK(imports == 2 && closes == 2);
    const int fallback_fd = memfd_create("tegra-cpu-handoff-raii", MFD_CLOEXEC);
    CHECK(fallback_fd >= 0 && ftruncate(fallback_fd, 4096) == 0);
    {
        const auto buffer = tegra::GemBuffer::import_dma_buf(device, fallback_fd);
        {
            const auto write = buffer->map_cpu();
            write.data()[0] = std::byte{2};
        }
        CHECK(buffer->poisoned() && sync_starts == 3 && sync_ends == 3);
    }
    CHECK(imports == 3 && closes == 3);
    close(fallback_fd);
    close(fd);
}
}

int main()
{
    check_cpu_handoff();
    std::vector<unsigned long> requests;
    std::int64_t first_deadline = 0;
    unsigned waits = 0;
    const tegra::Ioctl fake = [&](unsigned long request, void *arg) {
        requests.push_back(request);
        switch (request) {
        case DRM_IOCTL_TEGRA_CHANNEL_OPEN: {
            auto &open = *static_cast<drm_tegra_channel_open *>(arg);
            CHECK(open.host1x_class == 0xf0);
            open.context = 3;
            open.version = 0x19;
            return 0;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_CLOSE:
            CHECK(static_cast<drm_tegra_channel_close *>(arg)->context == 3);
            return 0;
        case DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE:
            static_cast<drm_tegra_syncpoint_allocate *>(arg)->id = 7;
            return 0;
        case DRM_IOCTL_TEGRA_SYNCPOINT_FREE:
            CHECK(static_cast<drm_tegra_syncpoint_free *>(arg)->id == 7);
            return 0;
        case DRM_IOCTL_TEGRA_SYNCPOINT_WAIT: {
            const auto &wait = *static_cast<drm_tegra_syncpoint_wait *>(arg);
            CHECK(wait.id == 7 && wait.threshold == 2);
            if (++waits == 1) {
                first_deadline = wait.timeout_ns;
                errno = EINTR;
                return -1;
            }
            if (waits == 2) {
                CHECK(wait.timeout_ns == first_deadline);
                errno = ETIMEDOUT;
                return -1;
            }
            return 0;
        }
        }
        std::abort();
    };
    {
        tegra::Channel channel(fake, 0xf0);
        tegra::Syncpoint syncpoint(fake);
        CHECK(channel.id() == 3 && channel.version() == 0x19);
        CHECK(!syncpoint.wait(2, std::chrono::nanoseconds(0)));
        CHECK(syncpoint.wait(2, std::chrono::milliseconds(1)));
    }
    CHECK(requests.front() == DRM_IOCTL_TEGRA_CHANNEL_OPEN);
    CHECK(requests.at(requests.size() - 2) == DRM_IOCTL_TEGRA_SYNCPOINT_FREE);
    CHECK(requests.back() == DRM_IOCTL_TEGRA_CHANNEL_CLOSE);

    {
        const auto adapter = [&] { return tegra::Ioctl(fake); };
        tegra::Channel owns_temporary(adapter(), 0xf0);
        CHECK(owns_temporary.id() == 3);
    }

    unsigned calls = 0;
    const tegra::Ioctl failure = [&](unsigned long request, void *) {
        CHECK(request == DRM_IOCTL_TEGRA_CHANNEL_OPEN);
        ++calls;
        errno = ENODEV;
        return -1;
    };
    try {
        tegra::Channel missing(failure, 0xf0);
        std::abort();
    } catch (const std::system_error &error) {
        CHECK(error.code().value() == ENODEV && calls == 1);
    }

    tegra::Gather gather(2);
    gather.append(0x10100002);
    for (const auto invalid : {tegra::BufferRange{2, 4096, 1, 1},
                               tegra::BufferRange{2, 4096, 4096, 1}}) {
        try {
            gather.address(0, invalid, 8);
            std::abort();
        } catch (const std::invalid_argument &) {
            CHECK(gather.words().size() == 1 && gather.relocations().empty());
        }
    }
    gather.address(0, {2, 4096, 1024, 2048}, 8, DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT);
    CHECK(gather.relocations().at(0).mapping == 2);
    CHECK(gather.relocations().at(0).flags == DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT);
    CHECK(gather.relocations().at(0).reloc.gather_offset_words == 1);
    CHECK(gather.relocations().at(0).reloc.target_offset == 1024);
    try {
        gather.address(0, {2, 4096, 0, 1}, 8);
        std::abort();
    } catch (const std::length_error &) {
        CHECK(gather.words().size() == 2 && gather.relocations().size() == 1);
    }
}
