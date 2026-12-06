#include "nvenc_vp9.hpp"
#include "vp9_probability.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string_view>

namespace {
unsigned number(std::string_view text)
{
    unsigned value;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
        throw std::invalid_argument("invalid VP9 probe dimension");
    return value;
}

void write(std::ofstream &out, const std::byte *data, std::size_t size)
{
    if (!out.write(reinterpret_cast<const char *>(data), size))
        throw std::runtime_error("failed writing VP9 probe output");
}

void dump_setup(unsigned width, unsigned height, const char *setup_path, const char *prob_path)
{
    const auto setup = tegra::nvenc_vp9_key_setup(width, height);
    const auto prob = tegra::vp9_xavier_encode_probabilities(true);
    std::ofstream config(setup_path, std::ios::binary), probabilities(prob_path, std::ios::binary);
    write(config, setup.data(), setup.size());
    write(probabilities, prob.data(), prob.size());
}

void save_ivf(const char *path, unsigned width, unsigned height,
              const std::vector<std::vector<std::byte>> &packets)
{
    const auto set = [](auto &header, unsigned offset, unsigned value, unsigned count) {
        for (unsigned i = 0; i < count; ++i)
            header[offset + i] = static_cast<std::byte>(value >> (i * 8));
    };
    std::array<std::byte, 32> header{};
    set(header, 0, 0x46494b44, 4); // DKIF.
    set(header, 6, 32, 2);
    set(header, 8, 0x30395056, 4); // VP90.
    set(header, 12, width, 2);
    set(header, 14, height, 2);
    set(header, 16, 24, 4);
    set(header, 20, 1, 4);
    set(header, 24, packets.size(), 4);
    std::ofstream out(path, std::ios::binary);
    write(out, header.data(), header.size());
    for (unsigned i = 0; i < packets.size(); ++i) {
        std::array<std::byte, 12> picture{};
        set(picture, 0, packets[i].size(), 4);
        set(picture, 4, i, 4);
        write(out, picture.data(), picture.size());
        write(out, packets[i].data(), packets[i].size());
    }
}
} // namespace

int main(int argc, char **argv)
{
    try {
        if (argc == 6 && std::string_view(argv[1]) == "--setup") {
            dump_setup(number(argv[2]), number(argv[3]), argv[4], argv[5]);
            return 0;
        }
        if (argc != 7 && argc != 9) {
            std::fprintf(stderr, "usage: %s DRM_NODE WIDTH HEIGHT INPUT.nv12 OUTPUT.ivf RECON.nv12 [FRAMES GOP]\n"
                                 "       %s --setup WIDTH HEIGHT SETUP.bin PROBABILITIES.bin\n", argv[0], argv[0]);
            return 2;
        }
        std::ifstream soc("/sys/devices/soc0/soc_id");
        unsigned id = 0;
        if (!(soc >> id) || id != 25)
            throw std::runtime_error("this probe requires Tegra194");
        const auto width = number(argv[2]), height = number(argv[3]);
        tegra::nvenc_vp9_key_setup(width, height);
        const auto device = std::make_shared<tegra::DrmDevice>(argv[1]);
        tegra::Vic42 vic(device);
        tegra::NvencVp9 encoder(device);
        const tegra::Nv12Layout layout{width, height, (width + 255U) & ~255U};
        auto linear = std::make_shared<tegra::GemBuffer>(device, layout.size());
        const auto frames = argc == 9 ? number(argv[7]) : 1;
        const auto gop = argc == 9 ? number(argv[8]) : 1;
        if (!frames || frames > 256 || !gop || gop > frames)
            throw std::invalid_argument("invalid VP9 probe frame count or GOP length");
        std::ifstream input(argv[4], std::ios::binary);
        std::ofstream recon(argv[6], std::ios::binary);
        std::vector<std::vector<std::byte>> packets;
        packets.reserve(frames);
        for (unsigned i = 0; i < frames; ++i) {
            {
                const auto pixels = linear->map_cpu();
                for (unsigned row = 0; row < height * 3 / 2; ++row)
                    if (!input.read(reinterpret_cast<char *>(pixels.data() + row * layout.stride), width))
                        throw std::runtime_error("incomplete VP9 input frame");
            }
            const bool key = i % gop == 0;
            auto picture = key ? encoder.encode_keyframe(vic, linear, layout) : encoder.encode_inter(vic, linear, layout);
            vic.detile_planes_420(picture.luma, picture.chroma, picture.layout, linear, layout,
                                  tegra::VicRect{0, 0, width - 1, height - 1});
            const auto pixels = linear->map_cpu();
            for (unsigned row = 0; row < height * 3 / 2; ++row)
                write(recon, pixels.data() + row * layout.stride, width);
            std::printf("VP9 Profile 0 %s frame %u %ux%u, %zu bytes\n",
                        key ? "key" : "inter", i, width, height, picture.packet.size());
            packets.push_back(std::move(picture.packet));
        }
        save_ivf(argv[5], width, height, packets);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
