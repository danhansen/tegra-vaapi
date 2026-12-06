#include "ivf.hpp"
#include "nvdec_vp8_setup.hpp"

#include <iostream>
#include <stdexcept>

namespace {
template<std::size_t N>
void write_bytes(const std::array<std::byte, N> &bytes)
{
    std::cout.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    if (!std::cout)
        throw std::runtime_error("failed to write VP8 firmware data");
}

void inspect(const char *path, bool setup)
{
    tegra::tools::IvfInput stream(path, "VP80");
    tegra::Vp8Dimensions previous;
    std::vector<std::byte> packet;
    unsigned index = 0;
    while (stream.read(packet)) {
        const auto frame = tegra::parse_vp8_frame(packet, previous);
        previous = frame.dimensions;
        if (setup) {
            const auto pitch = (frame.dimensions.width + 63) & ~63U;
            write_bytes(tegra::vp8_xavier_picture_setup(frame, packet.size(), pitch));
        } else {
            const auto refresh = unsigned(frame.refresh_last) | unsigned(frame.refresh_golden) << 1 |
                                 unsigned(frame.refresh_alternate) << 2;
            const auto references = tegra::next_vp8_references(frame);
            std::cout << "{\"frame\":" << index << ",\"width\":" << frame.dimensions.width
                      << ",\"height\":" << frame.dimensions.height << ",\"key\":" << frame.key
                      << ",\"visible\":" << frame.visible << ",\"version\":" << frame.version
                      << ",\"control\":[" << frame.control.offset << ',' << frame.control.bytes << ']'
                      << ",\"bytes\":" << packet.size() << ",\"quantizer\":" << frame.quantizer
                      << ",\"segmented\":" << frame.segmented
                      << ",\"segment_map\":" << frame.update_segment_map
                      << ",\"segment_features\":" << frame.update_segment_features
                      << ",\"refresh\":" << refresh
                      << ",\"entropy_refresh\":" << frame.refresh_entropy
                      << ",\"reference_slots\":[" << unsigned(references[0]) << ','
                      << unsigned(references[1]) << ',' << unsigned(references[2]) << "],\"tokens\":[";
            for (unsigned token = 0; token < frame.token_count; ++token)
                std::cout << (token ? "," : "") << '[' << frame.tokens[token].offset
                          << ',' << frame.tokens[token].bytes << ']';
            std::cout << "]}\n";
        }
        ++index;
    }
    if (!index)
        throw std::invalid_argument("VP8 IVF contains no packets");
}
}

int main(int argc, char **argv)
{
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--seed")
            write_bytes(tegra::vp8_xavier_probability_seed());
        else if (argc == 2)
            inspect(argv[1], false);
        else if (argc == 3 && std::string_view(argv[1]) == "--setup")
            inspect(argv[2], true);
        else {
            std::cerr << "usage: tegra-vp8-inspect [--setup] input.ivf | --seed\n";
            return 2;
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
