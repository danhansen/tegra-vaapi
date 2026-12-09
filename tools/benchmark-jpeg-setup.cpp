// Link with nvjpg_encode_setup.cpp, without LTO, to time the public setup function.
#include "nvjpg_encode_setup.hpp"

#include <chrono>
#include <cstdio>

int main()
{
    const auto quant = tegra::jpeg_scale_quantizers(tegra::jpeg_standard_quantizers(), 75);
    unsigned checksum = 0;
    constexpr unsigned repeats = 200000;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < repeats; ++i) {
        const auto width = 320U + (i % 8) * 16;
        const auto setup = tegra::nvjpg_encode_setup({width, 240, 512, 512, tegra::JpegInput::nv12}, quant);
        checksum += std::to_integer<unsigned>(setup[i % setup.size()]);
    }
    const auto ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start);
    std::printf("%.2f %u\n", ns.count() / repeats, checksum);
}
