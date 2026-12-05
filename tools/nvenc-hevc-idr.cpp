#include "nvenc_hevc.hpp"

#include <algorithm>
#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string_view>

namespace {
unsigned number(std::string_view text)
{
    unsigned value;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
        throw std::invalid_argument("invalid numeric argument");
    return value;
}
void write_bytes(std::ofstream &out, const std::vector<std::byte> &bytes)
{
    if (!out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size()))
        throw std::runtime_error("could not write probe output");
}

void write_output(const std::string &path, const std::vector<std::byte> &bytes)
{
    std::ofstream out(path, std::ios::binary);
    write_bytes(out, bytes);
    out.close();
    if (!out)
        throw std::runtime_error("could not close " + path);
}
}  // namespace

int main(int argc, char **argv)
{
    if (argc < 7 || argc > 11) {
        std::fprintf(stderr, "usage: %s DRM_NODE OUTPUT WIDTH HEIGHT {8|10} QP [RECONSTRUCTION_PREFIX [FRAME_COUNT [GOP [--retain]]]]\n", argv[0]);
        return 2;
    }
    try {
        std::ifstream soc("/sys/devices/soc0/soc_id");
        unsigned id = 0;
        if (!(soc >> id) || id != 25)
            throw std::runtime_error("this probe requires Tegra194");
        const bool inspect_reconstruction = argc >= 8;
        const bool check_lifetime = argc == 11;
        if (check_lifetime && std::string_view(argv[10]) != "--retain")
            throw std::invalid_argument("unknown reconstruction lifetime option");
        const auto frames = argc >= 9 ? number(argv[8]) : 1U;
        const auto gop = argc >= 10 ? number(argv[9]) : frames;
        if (!frames || frames > 256 || !gop || gop > frames || (check_lifetime && frames < 4))
            throw std::invalid_argument("invalid frame count or GOP");
        const auto width = number(argv[3]), height = number(argv[4]);
        const auto depth = number(argv[5]), qp = number(argv[6]);
        if (depth != 8 && depth != 10)
            throw std::invalid_argument("bit depth must be 8 or 10");
        auto device = std::make_shared<tegra::DrmDevice>(argv[1]);
        tegra::Vic42 vic(device);
        auto encoder = std::make_unique<tegra::NvencHevc>(device, width, height,
                                   depth == 10 ? tegra::Pixel420::p010 : tegra::Pixel420::nv12);
        const auto layout = encoder->source_layout();
        std::vector<std::shared_ptr<const tegra::NvencHevcSurface>> retained;
        auto source = std::make_shared<tegra::GemBuffer>(device, layout.size());
        std::ofstream coded(argv[2], std::ios::binary);
        std::ofstream linear;
        if (inspect_reconstruction)
            linear.open(std::string(argv[7]) + ".linear", std::ios::binary);
        if (!coded || (inspect_reconstruction && !linear))
            throw std::runtime_error("could not open probe output");
        for (unsigned frame = 0; frame < frames; ++frame) {
            {
                auto pixels = source->map_cpu();
                for (unsigned row = 0; row < layout.height * 3 / 2; ++row) {
                    const bool chroma = row >= layout.height;
                    const auto bottom = chroma ? row - layout.height >= height / 4 : row >= height / 2;
                    for (unsigned x = 0; x < layout.width; ++x) {
                        const auto quadrant = 2 * bottom + (x / 2 >= width / 4);
                        const auto base = !chroma ? 336U : (x % 2 ? 640U : 480U);
                        unsigned value = depth == 10 ? base + quadrant : base / 4 + 8 * quadrant;
                        if (inspect_reconstruction) {
                            const auto y = chroma ? 2 * (row - layout.height) : row;
                            const auto moving_edge = 24 + frame % 16 * 3;
                            const bool marker = x >= moving_edge && x < moving_edge + 40 && y >= 30 && y < 70;
                            const auto pattern = (x / (chroma ? 2U : 1U)) * (23U + row % 11) +
                                                 row * (13U + x % 7) + base +
                                                 (frames > 1 && marker ? 139U : 0U);
                            value = depth == 10 ? 64 + pattern % 876 : 16 + pattern % 219;
                        }
                        if (depth == 10)
                            value <<= 6;
                        auto *out = pixels.data() + row * layout.stride + x * (depth == 10 ? 2 : 1);
                        out[0] = static_cast<std::byte>(value);
                        if (depth == 10)
                            out[1] = static_cast<std::byte>(value >> 8);
                    }
                }
            }
            const bool idr = frame % gop == 0;
            if (check_lifetime && frame == 3 && !idr) {
                // This IDR asks to replace a published slot but fails during
                // VIC preparation. The preceding picture must remain usable.
                auto too_small = std::make_shared<tegra::GemBuffer>(device, 4096);
                bool rejected = false;
                try {
                    encoder->encode_idr(vic, too_small, qp);
                } catch (const std::invalid_argument &error) {
                    if (std::string_view(error.what()) != "invalid VIC input buffer")
                        throw;
                    rejected = true;
                }
                if (!rejected)
                    throw std::runtime_error("undersized HEVC input was accepted");
            }
            const auto picture = idr ? encoder->encode_idr(vic, source, qp) : encoder->encode_p(vic, source, qp);
            write_bytes(coded, picture.packet);
            if (check_lifetime && frame < 4)
                retained.push_back(picture.reconstruction);
            if (inspect_reconstruction)
                write_bytes(linear, encoder->download_reconstruction(vic, picture.reconstruction));
            std::printf("wrote %zu bytes for %u-bit %ux%u HEVC %s at requested QP %u"
                        " intra_cells=%" PRIu64 " inter_cells=%" PRIu64 "\n",
                        picture.packet.size(), depth, width, height, idr ? "IDR" : "P", qp,
                        picture.intra_cells, picture.inter_cells);
        }
        if (inspect_reconstruction) {
            const auto recon = encoder->snapshot_reconstruction();
            write_output(std::string(argv[7]) + ".luma", recon.luma);
            write_output(std::string(argv[7]) + ".chroma", recon.chroma);
            linear.close();
            if (!linear)
                throw std::runtime_error("could not close reconstructed output");
        }
        if (check_lifetime) {
            encoder.reset();
            std::ofstream late(std::string(argv[7]) + ".retained", std::ios::binary);
            const auto row_bytes = width * (depth == 10 ? 2 : 1);
            const tegra::Nv12Layout visible{width, height, (row_bytes + 255) & ~255U};
            auto output = std::make_shared<tegra::GemBuffer>(device, visible.size());
            for (const auto &picture : retained) {
                picture->detile(vic, output, visible, tegra::VicRect{0, 0, width - 1, height - 1});
                const auto pixels = output->map_cpu();
                for (unsigned y = 0; y < height * 3 / 2; ++y)
                    late.write(reinterpret_cast<const char *>(pixels.data() + y * visible.stride), row_bytes);
            }
            late.close();
            if (!late)
                throw std::runtime_error("could not save retained reconstructions");
        }
        coded.close();
        if (!coded)
            throw std::runtime_error("could not close coded output");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
