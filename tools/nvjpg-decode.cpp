#include "nvjpg_decode.hpp"

#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string_view>

namespace {
void write(std::ofstream &out, const std::byte *data, std::size_t size)
{
    if (!out.write(reinterpret_cast<const char *>(data), size))
        throw std::runtime_error("failed writing NVJPG output");
}

void write_plane(std::ofstream &out, const std::shared_ptr<tegra::GemBuffer> &plane,
                 unsigned width, unsigned height, unsigned pitch)
{
    const auto map = plane->map_cpu();
    for (unsigned row = 0; row < height; ++row)
        write(out, map.data() + row * pitch, width);
}
std::vector<std::byte> load(const char *path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto size = in.tellg();
    if (!in || size <= 0 || size > (1U << 26))
        throw std::invalid_argument("invalid JPEG input file");
    std::vector<std::byte> packet(size);
    if (!in.seekg(0).read(reinterpret_cast<char *>(packet.data()), packet.size()))
        throw std::runtime_error("could not read JPEG input file");
    return packet;
}

void decode_frame(tegra::NvjpgDecoder &decoder, const std::vector<std::byte> &packet,
                  const tegra::JpegDecodeImage &image, std::ofstream &out)
{
    const auto result = decoder.decode(packet, image);
    const auto &layout = result.layout;
    write_plane(out, result.y, layout.width, layout.height, layout.y_pitch);
    if (layout.chroma_width) {
        write_plane(out, result.u, layout.chroma_width, layout.chroma_height, layout.uv_pitch);
        write_plane(out, result.v, layout.chroma_width, layout.chroma_height, layout.uv_pitch);
    }
    std::printf("Decoded %ux%u with %u planes\n", layout.width, layout.height, image.components);
}

} // namespace

int main(int argc, char **argv)
{
    try {
        const bool sequence = argc > 1 && std::string_view(argv[1]) == "--sequence";
        if ((!sequence && argc != 4) || (sequence && argc < 5)) {
            std::fprintf(stderr, "usage: %s DRM_NODE INPUT.jpg OUTPUT.yuv\n"
                                 "       %s --setup INPUT.jpg SETUP.bin\n"
                                 "       %s --sequence DRM_NODE OUTPUT.yuv INPUT.jpg [INPUT.jpg ...]\n",
                         argv[0], argv[0], argv[0]);
            return 2;
        }
        if (!sequence && std::string_view(argv[1]) == "--setup") {
            const auto setup = tegra::nvjpg_decode_setup(tegra::parse_baseline_jpeg(load(argv[2])));
            std::ofstream out(argv[3], std::ios::binary);
            write(out, setup.data(), setup.size());
            return 0;
        }
        std::ifstream soc("/sys/devices/soc0/soc_id");
        unsigned id = 0;
        if (!(soc >> id) || id != 25)
            throw std::runtime_error("this probe requires Tegra194");
        auto device = std::make_shared<tegra::DrmDevice>(argv[sequence ? 2 : 1]);
        tegra::NvjpgDecoder decoder(device);
        std::ofstream out(argv[3], std::ios::binary);
        if (!sequence) {
            const auto packet = load(argv[2]);
            decode_frame(decoder, packet, tegra::parse_baseline_jpeg(packet), out);
        } else {
            std::optional<tegra::JpegDecodeTables> previous;
            for (int i = 4; i < argc; ++i) {
                const auto packet = load(argv[i]);
                auto image = tegra::parse_baseline_jpeg(packet, previous ? &*previous : nullptr);
                decode_frame(decoder, packet, image, out);
                previous = std::move(image.tables);
            }
        }
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
