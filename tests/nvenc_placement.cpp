#include "gem.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <system_error>

#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); } } while (false)

namespace {
struct FakeChannels {
    unsigned next = 0;
    int secondary_errno = 0;
    unsigned secondary_version = 0x19;
    std::map<unsigned, unsigned> open;

    std::shared_ptr<tegra::DrmDevice> device(int fd)
    {
        return std::make_shared<tegra::DrmDevice>(fd, [this](unsigned long request, void *arg) {
            if (request == DRM_IOCTL_VERSION) {
                auto *v = static_cast<drm_version *>(arg);
                std::memcpy(v->name, "tegra", sizeof("tegra"));
            } else if (request == DRM_IOCTL_TEGRA_CHANNEL_OPEN) {
                auto *v = static_cast<drm_tegra_channel_open *>(arg);
                const bool primary = v->host1x_class == 0x21 || v->host1x_class == 0xf0;
                CHECK(primary || v->host1x_class == 0x22 || v->host1x_class == 0xf5);
                if (!primary && secondary_errno) {
                    errno = secondary_errno;
                    return -1;
                }
                v->context = ++next;
                open.emplace(v->context, v->host1x_class);
                v->version = primary ? 0x19 : secondary_version;
                v->capabilities = DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT;
            } else if (request == DRM_IOCTL_TEGRA_CHANNEL_CLOSE) {
                CHECK(open.erase(static_cast<drm_tegra_channel_close *>(arg)->context) == 1);
            } else {
                std::abort();
            }
            return 0;
        });
    }

    bool is(const std::shared_ptr<tegra::EngineChannel> &channel, unsigned engine) const
    {
        return open.at(channel->channel().id()) == engine;
    }
};
}

int main()
{
    using tegra::EngineChannel;
    const int fd = memfd_create("tegra-render-node-locks", MFD_CLOEXEC);
    CHECK(fd >= 0);
    FakeChannels fake;
    auto device = fake.device(fd);
    auto other_open = fake.device(fd);
    {
        auto first = EngineChannel::open_nvenc(device);
        auto decoder = EngineChannel::open_nvdec(device);
        auto dec_placement = std::make_shared<tegra::CodecPlacement>();
        auto second_decoder = EngineChannel::open_nvdec(other_open, dec_placement);
        CHECK(fake.is(decoder, 0xf0));
        CHECK(fake.is(second_decoder, 0xf5));
        second_decoder.reset();
        decoder.reset();
        CHECK(fake.is(EngineChannel::open_nvdec(other_open, dec_placement), 0xf5));
        auto stable = std::make_shared<tegra::CodecPlacement>();
        auto second = EngineChannel::open_nvenc(other_open, stable);
        auto third = EngineChannel::open_nvenc(device);
        CHECK(fake.is(first, 0x21));
        CHECK(fake.is(second, 0x22));
        CHECK(fake.is(third, 0x21));
        // Keep the session alive while replacing its channel at a new IDR.
        second.reset();
        first.reset();
        second = EngineChannel::open_nvenc(other_open, stable);
        CHECK(fake.is(second, 0x22));
        first = EngineChannel::open_nvenc(device);
        CHECK(fake.is(first, 0x21));
    }
    CHECK(fake.open.empty());
    {
        auto first = EngineChannel::open_nvenc(device);
        auto decoder = EngineChannel::open_nvdec(device);
        fake.secondary_errno = ENODEV;
        CHECK(fake.is(EngineChannel::open_nvdec(other_open), 0xf0));
        CHECK(fake.is(EngineChannel::open_nvenc(other_open), 0x21));
        fake.secondary_errno = 0;
        fake.secondary_version = 0x18;
        CHECK(fake.is(EngineChannel::open_nvenc(other_open), 0x21));
        fake.secondary_version = 0x19;
        fake.secondary_errno = ENOMEM;
        try {
            EngineChannel::open_nvenc(other_open);
            std::abort();
        } catch (const std::system_error &e) {
            CHECK(e.code().value() == ENOMEM);
        }
        fake.secondary_errno = 0;
        CHECK(fake.is(EngineChannel::open_nvenc(other_open), 0x22));
    }
    CHECK(fake.open.empty());
    // An independent owner can occupy the entire hint range. Admission still
    // succeeds on the original encoder, and closing the owner restores striping.
    struct flock lock{};
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    lock.l_len = 0;
    CHECK(fcntl(fd, F_OFD_SETLK, &lock) == 0);
    {
        auto first = EngineChannel::open_nvenc(device);
        CHECK(fake.is(first, 0x21));
        CHECK(fake.is(EngineChannel::open_nvenc(other_open), 0x21));
    }
    lock.l_type = F_UNLCK;
    CHECK(fcntl(fd, F_OFD_SETLK, &lock) == 0);
    CHECK(close(fd) == 0);

    const int unopenable = eventfd(0, EFD_CLOEXEC);
    CHECK(unopenable >= 0);
    auto anonymous = fake.device(unopenable);
    CHECK(close(unopenable) == 0);
    {
        auto first = EngineChannel::open_nvenc(anonymous);
        CHECK(fake.is(first, 0x21));
        CHECK(fake.is(EngineChannel::open_nvenc(anonymous), 0x21));
    }
    CHECK(fake.open.empty());
}
