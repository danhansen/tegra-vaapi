#include "drm.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <exception>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <unistd.h>

namespace {

void check_syncpoint_job(const tegra::Ioctl &ioctl, const tegra::Channel &channel,
                         const tegra::Syncpoint &syncpoint)
{
    // Tegra194 INCR_SYNCPT with immediate condition. This gather has no
    // engine methods or buffer relocations and only advances our own counter.
    constexpr std::uint32_t nonincrementing_write_to_syncpoint = 0x20000001;
    if (syncpoint.id() > 0x3ff)
        throw std::runtime_error("syncpoint ID does not fit the Host1x command");
    tegra::Gather gather(2);
    gather.append(nonincrementing_write_to_syncpoint);
    gather.append(syncpoint.id());

    drm_tegra_submit_cmd command{};
    command.type = DRM_TEGRA_SUBMIT_CMD_GATHER_UPTR;
    command.gather_uptr.words = static_cast<std::uint32_t>(gather.words().size());
    drm_tegra_channel_submit submit{};
    submit.context = channel.id();
    submit.num_cmds = 1;
    submit.gather_data_words = command.gather_uptr.words;
    submit.cmds_ptr = reinterpret_cast<std::uintptr_t>(&command);
    submit.gather_data_ptr = reinterpret_cast<std::uintptr_t>(gather.words().data());
    submit.syncpt.id = syncpoint.id();
    submit.syncpt.increments = 1;
    // An ambiguous result is terminal for this probe. Do not resubmit.
    if (ioctl(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
        throw std::system_error(errno, std::generic_category(), "submit syncpoint-only gather");
    if (!syncpoint.wait(submit.syncpt.value, std::chrono::seconds(2)))
        throw std::runtime_error("syncpoint-only gather did not complete");
    std::printf("  gather completed at threshold %u\n", submit.syncpt.value);
}

}  // namespace

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/dev/dri/renderD128";
    const bool submit = argc > 2 && std::string_view(argv[2]) == "--syncpoint-only";
    if (argc > 3 || (argc == 3 && !submit)) {
        std::fprintf(stderr, "usage: %s [DRM_NODE [--syncpoint-only]]\n", argv[0]);
        return 2;
    }
    if (submit) {
        std::ifstream soc_id("/sys/devices/soc0/soc_id");
        unsigned id = 0;
        if (!(soc_id >> id) || id != 25) {
            std::fprintf(stderr, "syncpoint-only submission requires Tegra194\n");
            return 1;
        }
    }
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
            if (submit) {
                if (channel.version() != 0x19)
                    throw std::runtime_error("unexpected Tegra194 channel version");
                check_syncpoint_job(ioctl, channel, syncpoint);
            }
        } catch (const std::exception &error) {
            std::fprintf(stderr, "%s class=%#x %s\n", engine.name, engine.class_id, error.what());
            ++failures;
            if (submit)
                break;
        }
    }
    return failures ? 1 : 0;
}
