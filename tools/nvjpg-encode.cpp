#include "nvjpg_encode.hpp"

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
        throw std::invalid_argument("invalid NVJPG probe argument");
    return value;
}

void save(const char *path, const std::byte *data, std::size_t bytes)
{
    std::ofstream out(path, std::ios::binary);
    if (!out.write(reinterpret_cast<const char *>(data), bytes))
        throw std::runtime_error("could not write NVJPG probe output");
}
} // namespace

int main(int argc, char **argv)
{
    try {
        if (argc == 7 && std::string_view(argv[1]) == "--setup") {
            const auto width = number(argv[2]), height = number(argv[3]), quality = number(argv[4]);
            const auto pitch = (width + 255) & ~255U;
            const auto setup = tegra::nvjpg_encode_setup({width, height, pitch, pitch, tegra::JpegInput::nv12}, quality);
            const auto header = tegra::nvjpg_jpeg_header(width, height, quality);
            save(argv[5], setup.data(), setup.size());
            save(argv[6], header.data(), header.size());
            return 0;
        }
        if (argc != 7) {
            std::fprintf(stderr, "usage: %s DRM_NODE WIDTH HEIGHT QUALITY INPUT.nv12 OUTPUT.jpg\n"
                                 "       %s --setup WIDTH HEIGHT QUALITY SETUP.bin HEADER.bin\n", argv[0], argv[0]);
            return 2;
        }
        std::ifstream soc("/sys/devices/soc0/soc_id");
        unsigned id = 0;
        if (!(soc >> id) || id != 25)
            throw std::runtime_error("this probe requires Tegra194");
        const auto width = number(argv[2]), height = number(argv[3]), quality = number(argv[4]);
        const tegra::Nv12Layout layout{width, height, (width + 255) & ~255U};
        auto device = std::make_shared<tegra::DrmDevice>(argv[1]);
        auto input = std::make_shared<tegra::GemBuffer>(device, layout.size());
        {
            std::ifstream raw(argv[5], std::ios::binary);
            const auto map = input->map_cpu();
            for (unsigned row = 0; row < height * 3 / 2; ++row)
                if (!raw.read(reinterpret_cast<char *>(map.data() + row * layout.stride), width))
                    throw std::runtime_error("incomplete NVJPG input image");
        }
        tegra::NvjpgEncoder encoder(device);
        const auto jpeg = encoder.encode(std::move(input), layout, quality);
        save(argv[6], jpeg.data(), jpeg.size());
        std::printf("JPEG %ux%u at quality %u, %zu bytes\n", width, height, quality, jpeg.size());
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
