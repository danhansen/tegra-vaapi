#include "nvenc_h264.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {

void upload(std::shared_ptr<tegra::GemBuffer> linear, tegra::Nv12Layout layout,
            const std::vector<std::byte> &frame)
{
    const auto cpu = linear->map_cpu();
    for (unsigned row = 0; row < layout.height * 3 / 2; ++row)
        std::copy_n(frame.data() + row * layout.width, layout.width,
                    cpu.data() + row * layout.stride);
}

void encode(const char *node, const char *output, const char *filename)
{
    const auto device = std::make_shared<tegra::DrmDevice>(node);
    const auto layout = tegra::NvencH264::input_layout();
    const tegra::Nv12Layout planar{layout.width, layout.height, (layout.width + 255U) & ~255U};
    const auto linear = std::make_shared<tegra::GemBuffer>(device, planar.size());
    const auto tiled = std::make_shared<tegra::GemBuffer>(device, 2 * layout.uv_offset);
    tegra::Vic42 vic(device);
    tegra::NvencH264 encoder(device);
    const auto luma_size = layout.width * layout.height;
    std::vector<std::byte> frame(luma_size * 3 / 2);

    std::ifstream input;
    if (filename) {
        input.open(filename, std::ios::binary);
        if (!input)
            throw std::runtime_error("could not open NV12 input");
    } else {
        std::fill_n(frame.begin(), luma_size, std::byte{96});
        for (unsigned i = luma_size; i < frame.size(); i += 2) {
            frame[i] = std::byte{88};
            frame[i + 1] = std::byte{160};
        }
    }
    std::ofstream stream(output, std::ios::binary);
    unsigned count = 0;
    do {
        if (filename) {
            input.read(reinterpret_cast<char *>(frame.data()), frame.size());
            if (input.gcount() == 0 && input.eof())
                break;
            if (!input)
                throw std::runtime_error("incomplete NV12 input picture");
        }
        upload(linear, planar, frame);
        vic.tile_420(linear, planar, tiled, layout);
        const auto packet = encoder.encode_idr(tiled);
        stream.write(reinterpret_cast<const char *>(packet.data()), packet.size());
        if (!stream)
            throw std::runtime_error("could not save NVENC packet");
        ++count;
    } while (filename);
    stream.close();
    if (!stream || count == 0)
        throw std::runtime_error("missing encoded output");
    std::cout << "Encoded " << count << " NVENC IDR picture(s)\n";
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4) {
        std::cerr << "usage: " << argv[0] << " RENDER_NODE OUTPUT.264 [INPUT_320x240.nv12]\n";
        return 2;
    }
    try {
        encode(argv[1], argv[2], argc == 4 ? argv[3] : nullptr);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
