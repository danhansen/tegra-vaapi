#include "vic.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <stdexcept>

namespace {

void check_nv12(const std::shared_ptr<tegra::DrmDevice> &device, tegra::Vic42 &vic)
{
    constexpr tegra::Nv12Layout source_layout{64, 32, 256};
    constexpr tegra::Nv12Layout target_layout{64, 32, 512};
    auto source = std::make_shared<tegra::GemBuffer>(device, source_layout.size());
    auto target = std::make_shared<tegra::GemBuffer>(device, target_layout.size() + 4096);
    constexpr auto sentinel = std::byte{0x67};
    {
        auto source_map = source->map_cpu();
        auto target_map = target->map_cpu();
        std::fill_n(source_map.data(), source->size(), std::byte{0xfe});
        std::fill_n(target_map.data(), target->size(), sentinel);
        for (unsigned y = 0; y < source_layout.height * 3 / 2; ++y) {
            for (unsigned x = 0; x < source_layout.width; ++x) {
                const unsigned sample = y < source_layout.height ? 16 + (y * 13 + x * 7) % 220
                    : (x % 2 ? 160 : 48) + (y * 3 + x / 2) % 48;
                source_map.data()[y * source_layout.stride + x] = static_cast<std::byte>(sample);
            }
        }

    }
    vic.blit_nv12(source, source_layout, target, target_layout);
    const auto source_map = source->map_cpu();
    const auto target_map = target->map_cpu();
    for (unsigned y = 0; y < target_layout.height * 3 / 2; ++y) {
        for (unsigned x = 0; x < target_layout.width; ++x) {
            const auto actual = target_map.data()[y * target_layout.stride + x];
            const auto expected = source_map.data()[y * source_layout.stride + x];
            if (actual != expected) {
                std::fprintf(stderr, "NV12 mismatch row=%u x=%u actual=%u expected=%u\n",
                             y, x, std::to_integer<unsigned>(actual),
                             std::to_integer<unsigned>(expected));
                throw std::runtime_error("VIC NV12 copy differs from its source");
            }
        }
    }
    if (!std::all_of(target_map.data() + target_layout.size(), target_map.data() + target->size(),
                     [](std::byte value) { return value == sentinel; }))
        throw std::runtime_error("VIC NV12 copy wrote outside the image extent");
    std::puts("VIC4.2 verified exact NV12 luma and UV copy with different pitches");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc > 2) {
        std::fprintf(stderr, "usage: %s [DRM_NODE]\n", argv[0]);
        return 2;
    }
    std::ifstream soc_id("/sys/devices/soc0/soc_id");
    unsigned id = 0;
    if (!(soc_id >> id) || id != 25) {
        std::fprintf(stderr, "This probe requires Tegra194\n");
        return 1;
    }
    try {
        auto device = std::make_shared<tegra::DrmDevice>(argc > 1 ? argv[1] : "/dev/dri/renderD128");
        tegra::Vic42 vic(device);
        constexpr tegra::ArgbLayout layout{64, 32, 256};
        const auto extent = layout.size();
        auto output = std::make_shared<tegra::GemBuffer>(device, extent + 4096);
        constexpr auto sentinel = std::byte{0x67};
        {
            auto output_map = output->map_cpu();
            std::fill_n(output_map.data(), output->size(), sentinel);
        }
        constexpr std::array red{std::byte{0}, std::byte{0}, std::byte{0xff}, std::byte{0xff}};
        constexpr std::array green{std::byte{0}, std::byte{0xff}, std::byte{0}, std::byte{0xff}};
        vic.fill(output, layout, {0, 0, 63, 31}, 0xffff0000);
        vic.fill(output, layout, {16, 8, 47, 23}, 0xff00ff00);
        const auto output_map = output->map_cpu();
        for (unsigned y = 0; y < layout.height; ++y)
            for (unsigned x = 0; x < layout.width; ++x) {
                const auto &pixel = x >= 16 && x <= 47 && y >= 8 && y <= 23 ? green : red;
                const auto actual = output_map.data() + (y * layout.stride + x) * 4;
                if (!std::equal(pixel.begin(), pixel.end(), actual)) {
                    std::fprintf(stderr, "VIC readback mismatch at (%u,%u) %02x%02x%02x%02x\n",
                                 x, y, std::to_integer<unsigned>(actual[3]),
                                 std::to_integer<unsigned>(actual[2]),
                                 std::to_integer<unsigned>(actual[1]),
                                 std::to_integer<unsigned>(actual[0]));
                    return 1;
                }
            }
        if (!std::all_of(output_map.data() + extent, output_map.data() + output->size(),
                         [=](std::byte value) { return value == sentinel; }))
            throw std::runtime_error("VIC wrote outside the image extent");
        std::printf("VIC4.2 verified 2048 ARGB pixels and 4096 unused guard bytes\n");
        check_nv12(device, vic);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
