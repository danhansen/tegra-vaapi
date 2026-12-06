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
void fill_444(tegra::GemBuffer &source, tegra::Linear444 layout, unsigned frame)
{
    const auto bytes = tegra::sample_bytes(layout.format);
    auto pixels = source.map_cpu();
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto offset = plane ? layout.luma_size() : 0;
        const auto stride = plane ? layout.chroma_stride : layout.stride;
        for (unsigned y = 0; y < layout.height; ++y) {
            auto *row = pixels.data() + offset + y * stride;
            for (unsigned x = 0; x < (plane + 1) * layout.width; ++x) {
                const auto col = x / (plane + 1);
                const auto base = plane ? (x % 2 ? 160U : 48U) : 24U;
                const auto marker = col >= 24 + frame * 3 && col < 64 + frame * 3 && y >= 30 && y < 70;
                const auto delta = (col * 13 + y * 7 + (marker ? 31 : 0)) % 48;
                const auto value = bytes == 1 ? base + delta :
                    ((base + delta) * 4 + (col + 3 * y) % 4) << 6;
                for (unsigned b = 0; b < bytes; ++b)
                    row[x * bytes + b] = static_cast<std::byte>(value >> (8 * b));
            }
        }
    }
}
}  // namespace

int main(int argc, char **argv)
{
    if (argc < 7 || (argc > 11 && argc != 17)) {
        std::fprintf(stderr, "usage: %s DRM_NODE OUTPUT WIDTH HEIGHT {8|10|nv24|p410} QP [RECONSTRUCTION_PREFIX [FRAME_COUNT [GOP [--retain|--b]]]]\n"
                     "       Replace --retain with --rate-control cbr|vbr TARGET PEAK VBV FPS INPUT for raw 4:2:0.\n", argv[0]);
        return 2;
    }
    try {
        std::ifstream soc("/sys/devices/soc0/soc_id");
        unsigned id = 0;
        if (!(soc >> id) || id != 25)
            throw std::runtime_error("this probe requires Tegra194");
        const bool inspect_reconstruction = argc >= 8;
        const bool check_lifetime = argc == 11 && std::string_view(argv[10]) == "--retain";
        const bool reordered = argc == 11 && std::string_view(argv[10]) == "--b";
        const bool rate_control = argc == 17;
        if (argc == 11 && !check_lifetime && !reordered)
            throw std::invalid_argument("unknown reconstruction lifetime option");
        const auto frames = argc >= 9 ? number(argv[8]) : 1U;
        const auto gop = argc >= 10 ? number(argv[9]) : frames;
        if (!frames || frames > 256 || !gop || gop > frames || (check_lifetime && frames < 4))
            throw std::invalid_argument("invalid frame count or GOP");
        const auto width = number(argv[3]), height = number(argv[4]);
        const std::string_view mode(argv[5]);
        const bool full_chroma = mode == "nv24" || mode == "p410";
        const auto depth = full_chroma ? (mode == "p410" ? 10U : 8U) : number(mode);
        const auto qp = number(argv[6]);
        if (depth != 8 && depth != 10)
            throw std::invalid_argument("bit depth must be 8 or 10");
        if (reordered && (gop != 8 || frames % gop))
            throw std::invalid_argument("HEVC B-picture probe needs complete eight-picture GOPs");
        if (full_chroma && check_lifetime)
            throw std::invalid_argument("retained 4:4:4 readback is not implemented in this probe");
        std::optional<tegra::NvencRateControl> rate;
        std::ifstream input;
        if (rate_control) {
            const std::string_view mode_option(argv[11]);
            const auto fps = number(argv[15]);
            if (full_chroma || std::string_view(argv[10]) != "--rate-control" ||
                (mode_option != "cbr" && mode_option != "vbr") || !fps || fps > 240)
                throw std::invalid_argument("invalid HEVC rate-control arguments");
            rate = tegra::NvencRateControl{mode_option == "cbr" ? tegra::NvencRateMode::cbr : tegra::NvencRateMode::vbr,
                number(argv[12]), number(argv[13]), number(argv[14]), fps * 256, gop};
            input.open(argv[16], std::ios::binary);
            if (!input)
                throw std::runtime_error("could not open probe input");
        }
        auto device = std::make_shared<tegra::DrmDevice>(argv[1]);
        tegra::Vic42 vic(device);
        const tegra::NvencHevcFormat format = full_chroma ?
            tegra::NvencHevcFormat{depth == 10 ? tegra::Pixel444::p410 : tegra::Pixel444::nv24} :
            tegra::NvencHevcFormat{depth == 10 ? tegra::Pixel420::p010 : tegra::Pixel420::nv12};
        auto encoder = std::make_unique<tegra::NvencHevc>(device, width, height, format, 153, rate);
        const auto layout = full_chroma ? tegra::Nv12Layout{} : encoder->source_layout();
        std::vector<std::shared_ptr<const tegra::NvencHevcSurface>> retained;
        auto source = std::make_shared<tegra::GemBuffer>(device,
            full_chroma ? encoder->source_layout_444().size() : layout.size());
        std::ofstream coded(argv[2], std::ios::binary);
        std::ofstream linear;
        if (inspect_reconstruction)
            linear.open(std::string(argv[7]) + ".linear", std::ios::binary);
        if (!coded || (inspect_reconstruction && !linear))
            throw std::runtime_error("could not open probe output");
        constexpr std::array order{0U, 3U, 1U, 2U, 6U, 4U, 5U, 7U};
        for (unsigned frame = 0; frame < frames; ++frame) {
            const unsigned position = frame % gop;
            const unsigned display_frame = reordered ? frame - position + order[position] : frame;
            const auto display_order = reordered ? std::optional{tegra::NvencHevcOrder{order[position], 3}} : std::nullopt;
            const bool b = reordered && (position == 2 || position == 3 || position == 5 || position == 6);
            if (rate) {
                auto pixels = source->map_cpu();
                const unsigned row_bytes = width * (depth == 10 ? 2 : 1);
                std::fill_n(pixels.data(), layout.size(), std::byte{0});
                for (unsigned plane = 0; plane < 2; ++plane) {
                    const unsigned offset = plane ? layout.stride * layout.height : 0;
                    for (unsigned y = 0; y < height / (plane + 1); ++y) {
                        auto *row = pixels.data() + offset + y * layout.stride;
                        if (!input.read(reinterpret_cast<char *>(row), row_bytes))
                            throw std::runtime_error("short HEVC rate-control input");
                    }
                }
            } else if (full_chroma) {
                fill_444(*source, encoder->source_layout_444(), display_frame);
            } else {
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
                            const auto moving_edge = 24 + display_frame % 16 * 3;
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
            const auto picture_qp = rate ? (idr ? 25U : 28U) : qp;
            const auto picture = idr ? encoder->encode_idr(vic, source, picture_qp, {}, false, 0, display_order)
                : b ? encoder->encode_b(vic, source, picture_qp, *display_order)
                    : encoder->encode_p(vic, source, picture_qp, {}, false, display_order);
            write_bytes(coded, picture.packet);
            if (check_lifetime && frame < 4)
                retained.push_back(picture.reconstruction);
            if (inspect_reconstruction) {
                if (reordered) {
                    const auto frame_bytes = std::streamoff(width) * height * (full_chroma ? 6 : 3) / 2 *
                                             (depth == 10 ? 2 : 1);
                    linear.seekp(display_frame * frame_bytes);
                }
                write_bytes(linear, encoder->download_reconstruction(vic, picture.reconstruction));
            }
            std::printf("wrote %zu bytes for %u-bit %ux%u HEVC %s at requested QP %u, average QP %u"
                        " intra_cells=%" PRIu64 " inter_cells=%" PRIu64 "\n",
                        picture.packet.size(), depth, width, height, idr ? "IDR" : b ? "B" : "P", picture_qp, picture.average_qp,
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
