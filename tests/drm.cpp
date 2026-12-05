#include "drm.hpp"

#include <cerrno>
#include <cstdlib>
#include <stdexcept>
#include <system_error>
#include <vector>

#define CHECK(expr) do { if (!(expr)) std::abort(); } while (false)

int main()
{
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
