#include "vp9_header.hpp"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::cerr << "usage: " << argv[0] << " RAW_VP9_KEYFRAME\n";
        return 2;
    }
    try {
        std::ifstream input(argv[1], std::ios::binary | std::ios::ate);
        const auto length = input.tellg();
        if (length <= 0 || length > 16 * 1024 * 1024)
            throw std::runtime_error("raw VP9 key frame has an invalid file size");
        std::vector<std::byte> packet(static_cast<std::size_t>(length));
        input.seekg(0);
        if (!input.read(reinterpret_cast<char *>(packet.data()), length))
            throw std::runtime_error("could not read the VP9 key frame");
        const auto frame = tegra::parse_vp9_keyframe(packet);
        std::cout << "profile=" << frame.profile << " depth=" << frame.depth
                  << " width=" << frame.width << " height=" << frame.height
                  << " header=" << frame.header_bytes << " compressed=" << frame.compressed_bytes
                  << " transform=" << frame.transform_mode << " quantizer=" << frame.quantizer << " y_dc=" << frame.y_dc
                  << " uv_dc=" << frame.uv_dc << " uv_ac=" << frame.uv_ac
                  << " filter_level=" << frame.filter_level << " filter_sharpness=" << frame.filter_sharpness
                  << " tile_columns=" << (1U << frame.tile_columns_log2)
                  << " tile_rows=" << (1U << frame.tile_rows_log2) << '\n';
        for (const auto &tile : frame.tiles)
            std::cout << "tile=" << tile.offset << ',' << tile.bytes << ','
                      << tile.width_sb << ',' << tile.height_sb << '\n';
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
