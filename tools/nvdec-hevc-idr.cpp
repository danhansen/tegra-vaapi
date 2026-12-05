#include "nvdec_hevc.hpp"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

int main(int argc, char **argv)
{
    const bool main10 = argc == 5 && std::string_view(argv[4]) == "--main10";
    if (argc != 4 && !main10) {
        std::cerr << "usage: " << argv[0] << " RENDER_NODE IDR.annexb OUTPUT [--main10]\n";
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
        tegra::HevcIdr parameters;
        parameters.depth = main10 ? 10 : 8;
        const auto decoded = tegra::decode_hevc_idr(device, parameters, stream);
        const auto bytes = decoded.layout.stride * decoded.layout.height * 3 / 2;
        auto image = std::make_shared<tegra::GemBuffer>(device, bytes);
        tegra::Vic42 vic(device);
        if (main10)
            vic.detile_p010(decoded.pixels, decoded.layout, image, {1280, 720, 2560});
        else
            vic.detile_420(decoded.pixels, decoded.layout, image, {1280, 720, 1280});
        const auto view = image->map_cpu();
        std::ofstream output(argv[3], std::ios::binary);
        output.write(reinterpret_cast<const char *>(view.data()), bytes);
        output.close();
        if (!output)
            throw std::runtime_error("could not save NVDEC output");
        std::cout << "HEVC " << parameters.depth << "-bit IDR verified " << decoded.intra_blocks << " intra blocks\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
