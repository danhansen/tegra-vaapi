#include "drm.hpp"

#include <array>
#include <cstdio>
#include <exception>
#include <string_view>

#include <fcntl.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/dev/dri/renderD128";
    const int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        std::perror(path);
        return 1;
    }
    const auto ioctl = tegra::system_ioctl(fd);
    char name[32]{};
    drm_version version{};
    version.name = name;
    version.name_len = sizeof(name) - 1;
    if (ioctl(DRM_IOCTL_VERSION, &version) < 0) {
        std::perror("DRM version query");
        close(fd);
        return 1;
    }
    if (std::string_view(name) != "tegra") {
        std::fprintf(stderr, "%s is not a Tegra DRM node\n", path);
        close(fd);
        return 1;
    }
    struct Engine {
        const char *name;
        std::uint32_t class_id;
    };
    constexpr std::array<Engine, 5> engines{{
        {"NVDEC", 0xf0}, {"NVDEC1", 0xf5}, {"VIC", 0x5d},
        {"NVENC", 0x21}, {"NVENC1", 0x22},
    }};
    int failures = 0;
    close(fd);
    for (const auto &engine : engines) {
        try {
            tegra::Channel channel(ioctl, engine.class_id);
            tegra::Syncpoint syncpoint(ioctl);
            std::printf("%s class=%#x ctx=%u version=%#x caps=%#x syncpoint=%u\n",
                        engine.name, engine.class_id, channel.id(), channel.version(),
                        channel.capabilities(), syncpoint.id());
        } catch (const std::exception &error) {
            std::fprintf(stderr, "%s class=%#x %s\n", engine.name, engine.class_id, error.what());
            ++failures;
        }
    }
    return failures ? 1 : 0;
}
