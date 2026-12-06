#include "ivf.hpp"
#include "nvdec_vp8.hpp"

#include <iostream>
#include <stdexcept>

int main(int argc, char **argv)
{
    if (argc != 3) {
        std::cerr << "usage: tegra-nvdec-vp8-sequence DRM_NODE INPUT.ivf > OUTPUT.nv12\n";
        return 2;
    }
    try {
        std::ifstream soc("/sys/devices/soc0/soc_id");
        unsigned id = 0;
        if (!(soc >> id) || id != 25)
            throw std::runtime_error("this probe requires Tegra194");

        tegra::tools::IvfInput input(argv[2], "VP80");
        auto device = std::make_shared<tegra::DrmDevice>(argv[1]);
        tegra::NvdecVp8 decoder(device);
        tegra::Vic42 vic(device);
        std::shared_ptr<tegra::GemBuffer> linear;
        std::vector<std::byte> packet;
        unsigned coded = 0, shown = 0;
        while (input.read(packet)) {
            const auto frame = decoder.decode(packet);
            ++coded;
            if (!frame.visible)
                continue;
            const auto width = frame.layout.width;
            const auto height = frame.layout.height;
            const tegra::Nv12Layout layout{width, height, (width + 255) & ~255U};
            if (!linear || linear->size() < layout.size())
                linear = std::make_shared<tegra::GemBuffer>(device, layout.size());
            frame.detile(vic, linear, layout);
            const auto map = linear->map_cpu();
            for (unsigned row = 0; row < height * 3 / 2; ++row)
                std::cout.write(reinterpret_cast<const char *>(map.data() + row * layout.stride), width);
            if (!std::cout)
                throw std::runtime_error("failed to write VP8 output");
            ++shown;
        }
        if (!coded)
            throw std::invalid_argument("empty VP8 IVF");
        std::cerr << "VP8 decoded " << coded << " pictures and presented " << shown << '\n';
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
