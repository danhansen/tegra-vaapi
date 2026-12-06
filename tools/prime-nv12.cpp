#include "vic.hpp"

#include <cstdio>
#include <fcntl.h>
#include <stdexcept>
#include <system_error>
#include <unistd.h>

namespace {

struct File {
    int fd;
    ~File() { close(fd); }
};

void require(bool value, const char *description)
{
    if (!value)
        throw std::runtime_error(description);
}

std::byte pattern(unsigned x, unsigned y)
{
    return static_cast<std::byte>(32 + (11 * x + 17 * y) % 192);
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s DRM_RENDER_NODE\n", argv[0]);
        return 2;
    }
    try {
        constexpr tegra::Nv12Layout layout{320, 240, 512};
        const auto device = std::make_shared<tegra::DrmDevice>(argv[1]);
        auto source = std::make_shared<tegra::GemBuffer>(device, layout.size());
        {
            const auto map = source->map_cpu();
            for (unsigned y = 0; y < layout.height * 3 / 2; ++y)
                for (unsigned x = 0; x < layout.width; ++x)
                    map.data()[y * layout.stride + x] = pattern(x, y);
        }

        File exported{source->export_dma_buf()};
        require(fcntl(exported.fd, F_GETFD) & FD_CLOEXEC, "exported descriptor is not close-on-exec");
        {
            auto first = tegra::GemBuffer::import_dma_buf(device, exported.fd);
            File duplicate{fcntl(exported.fd, F_DUPFD_CLOEXEC, 0)};
            require(duplicate.fd >= 0, "could not duplicate DMA-buf fixture descriptor");
            auto second = tegra::GemBuffer::import_dma_buf(device, duplicate.fd);
            require(first == source && second == source, "duplicate PRIME imports acquired independent GEM owners");
            const auto active = first->map_cpu();
            bool blocked = false;
            try {
                const auto overlap = second->map_cpu();
            } catch (const std::system_error &error) {
                blocked = error.code() == std::errc::device_or_resource_busy;
            }
            require(blocked, "DMA-buf aliases did not share CPU access reservations");
        }

        std::weak_ptr<tegra::GemBuffer> old = source;
        source.reset();
        require(old.expired(), "exported descriptor kept the userspace GEM object alive");
        auto imported = tegra::GemBuffer::import_dma_buf(device, exported.fd);
        require(imported->size() >= layout.size(), "registered PRIME extent is too small");

        auto output = std::make_shared<tegra::GemBuffer>(device, layout.size());
        File output_fd{output->export_dma_buf()};
        tegra::Vic42 vic(device);
        vic.blit_nv12(imported, layout, output, layout);
        output.reset();
        auto copy = tegra::GemBuffer::import_dma_buf(device, output_fd.fd);
        const auto pixels = copy->map_cpu();
        for (unsigned y = 0; y < layout.height * 3 / 2; ++y)
            for (unsigned x = 0; x < layout.width; ++x)
                require(pixels.data()[y * layout.stride + x] == pattern(x, y), "VIC PRIME copy changed pixels");
        std::puts("PRIME aliases, exported lifetime and exact NV12 VIC copy verified.");
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
