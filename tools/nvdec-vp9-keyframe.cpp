#include "nvdec_vp9.hpp"
#include "vp9_probability.hpp"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
std::vector<std::byte> read_packet(const char *path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto length = input.tellg();
    if (length <= 0 || length > 1572864 - 4096)
        throw std::runtime_error("invalid VP9 packet file size");
    std::vector<std::byte> packet(static_cast<std::size_t>(length));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char *>(packet.data()), length))
        throw std::runtime_error("could not read VP9 packet");
    return packet;
}
}

int main(int argc, char **argv)
{
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--probabilities-only") {
            const auto probabilities = tegra::vp9_keyframe_probabilities(read_packet(argv[2]));
            std::cout.write(reinterpret_cast<const char *>(probabilities.data()), probabilities.size());
            if (!std::cout)
                throw std::runtime_error("could not save generated VP9 probability table");
            return 0;
        }
        if (argc != 5) {
            std::cerr << "usage: " << argv[0] << " DRM_NODE KEYFRAME GENERATED_PROBABILITIES OUTPUT\n";
            return 2;
        }
        std::ifstream soc("/sys/devices/soc0/soc_id");
        unsigned id = 0;
        if (!(soc >> id) || id != 25)
            throw std::runtime_error("this probe requires Tegra194");
        const auto packet = read_packet(argv[2]);
        const auto probabilities = tegra::vp9_keyframe_probabilities(packet);
        std::ofstream table(argv[3], std::ios::binary);
        table.write(reinterpret_cast<const char *>(probabilities.data()), probabilities.size());
        table.close();
        if (!table)
            throw std::runtime_error("could not save generated VP9 probability table");
        std::ofstream out(argv[4], std::ios::binary);
        if (!out)
            throw std::runtime_error("could not open VP9 output");

        auto device = std::make_shared<tegra::DrmDevice>(argv[1]);
        tegra::NvdecVp9 decoder(device);
        tegra::Vic42 vic(device);
        const auto first = decoder.decode_keyframe(packet);
        const auto second = decoder.decode_keyframe(packet);
        if (first.pixels == second.pixels)
            throw std::runtime_error("second VP9 decode reused a retained output");
        const auto &layout = first.layout;
        const bool ten = layout.format == tegra::Pixel420::p010;
        const unsigned row_bytes = layout.width * (ten ? 2 : 1);
        const tegra::Nv12Layout linear{layout.width, layout.height, (row_bytes + 255) & ~255U};
        auto destination = std::make_shared<tegra::GemBuffer>(device, linear.size());
        for (const auto *frame : {&first, &second}) {
            if (ten)
                vic.detile_p010(frame->pixels, frame->layout, destination,
                                {linear.width, linear.height, linear.stride});
            else
                vic.detile_420(frame->pixels, frame->layout, destination, linear);
            const auto map = destination->map_cpu();
            for (unsigned y = 0; y < linear.height * 3 / 2; ++y)
                out.write(reinterpret_cast<const char *>(map.data() + y * linear.stride), row_bytes);
            std::cout << "VP9 key frame: " << frame->intra_blocks << " intra 8x8 blocks\n";
        }
        out.close();
        if (!out)
            throw std::runtime_error("could not save VP9 output");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
