#include "nvdec_hevc.hpp"

#include <fstream>
#include <iostream>
#include <stdexcept>

int main(int argc, char **argv)
{
    if (argc != 4) {
        std::cerr << "usage: " << argv[0] << " RENDER_NODE IDR.annexb OUTPUT.nv12\n";
        return 2;
    }
    try {
        std::ifstream input(argv[2], std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        if (size <= 0 || size > 1572864)
            throw std::runtime_error("invalid Main HEVC IDR input size");
        std::vector<std::byte> stream(static_cast<std::size_t>(size));
        input.seekg(0);
        if (!input.read(reinterpret_cast<char *>(stream.data()), size))
            throw std::runtime_error("could not read Main HEVC IDR input");

        auto device = std::make_shared<tegra::DrmDevice>(argv[1]);
        const auto decoded = tegra::decode_hevc_main_idr(device, {}, stream);
        const tegra::Nv12Layout linear{1280, 720, 1280};
        auto image = std::make_shared<tegra::GemBuffer>(device, linear.size());
        tegra::Vic42 vic(device);
        vic.detile_420(decoded.pixels, decoded.layout, image, linear);
        const auto view = image->map_cpu();
        std::ofstream output(argv[3], std::ios::binary);
        output.write(reinterpret_cast<const char *>(view.data()), linear.size());
        output.close();
        if (!output)
            throw std::runtime_error("could not save NVDEC output");
        std::cout << "HEVC Main IDR verified " << decoded.intra_blocks << " intra blocks\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
