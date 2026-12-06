#include "nvenc_h264.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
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

void encode(const char *node, const char *output, const char *filename, bool ip, bool reordered,
            const char *reconstruction_path, unsigned width, unsigned height, unsigned level,
            unsigned profile, bool transform8x8, bool constrained_high,
            std::optional<tegra::NvencH264RateControl> rate)
{
    const auto device = std::make_shared<tegra::DrmDevice>(node);
    const auto layout = tegra::NvencH264::input_layout(width, height);
    const tegra::Nv12Layout planar{layout.width, layout.height, (layout.width + 255U) & ~255U};
    const auto linear = std::make_shared<tegra::GemBuffer>(device, planar.size());
    tegra::Vic42 vic(device);
    tegra::NvencH264 encoder(device, width, height, false, rate);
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
    tegra::NvencIdrParameters parameters;
    parameters.headers.width = width;
    parameters.headers.height = height;
    parameters.headers.level = level;
    parameters.headers.profile_idc = profile;
    parameters.headers.transform8x8 = transform8x8;
    parameters.headers.constrained_high = constrained_high;
    if (rate) {
        auto &vui = parameters.headers.vui.emplace();
        vui.timing = vui.fixed_rate = true;
        vui.tick = 256;
        vui.scale = 2 * rate->fps_256;
    }
    const unsigned intra_period = rate ? rate->intra_period : 8;
    constexpr std::array display_order{0U, 3U, 1U, 2U, 6U, 4U, 5U, 7U};
    constexpr std::array surface_order{0U, 1U, 2U, 2U, 0U, 2U, 2U, 1U};
    unsigned frames = 0;
    if (reordered) {
        const auto bytes = std::filesystem::file_size(filename);
        if (!bytes || bytes % (display_order.size() * frame.size()) || bytes / frame.size() > 1024)
            throw std::invalid_argument("B-picture probe needs complete eight-picture NV12 GOPs");
        frames = bytes / frame.size();
    }
    std::array<std::shared_ptr<tegra::GemBuffer>, 3> reconstruction;
    if (ip || reordered) {
        parameters.headers.max_references = reordered ? 2 : 1;
        parameters.headers.default_l0_references = 1;
        for (unsigned i = 0; i < (reordered ? 3U : 2U); ++i)
            reconstruction[i] = std::make_shared<tegra::GemBuffer>(device, tegra::NvencH264::reconstruction_size(layout));
    }
    std::ofstream reconstructed;
    std::shared_ptr<tegra::GemBuffer> readback;
    if (reconstruction_path) {
        reconstructed.open(reconstruction_path, std::ios::binary);
        if (!reconstructed)
            throw std::runtime_error("could not open reconstructed output");
        readback = std::make_shared<tegra::GemBuffer>(device, planar.size());
    }
    unsigned count = 0;
    do {
        const unsigned within_gop = count % intra_period;
        const unsigned display = reordered ? count - within_gop + display_order[within_gop] : count;
        if (filename) {
            if (reordered) {
                if (count == frames)
                    break;
                input.seekg(std::streamoff(display) * frame.size());
            }
            input.read(reinterpret_cast<char *>(frame.data()), frame.size());
            if (input.gcount() == 0 && input.eof())
                break;
            if (!input)
                throw std::runtime_error("incomplete NV12 input picture");
        }
        upload(linear, planar, frame);
        const unsigned target_index = reordered ? surface_order[within_gop] : count & 1;
        const auto &target = reconstruction[target_index];
        if (reordered) {
            parameters.display_order = display_order[within_gop];
            parameters.ip_period = 3;
        }
        const auto result = target_index == 2
            ? encoder.encode_b(vic, linear, planar, parameters, target)
            : (ip || reordered) && within_gop
                ? encoder.encode_p(vic, linear, planar, parameters, target)
                : encoder.encode_idr(vic, linear, planar, parameters, target);
        stream.write(reinterpret_cast<const char *>(result.packet.data()), result.packet.size());
        if (readback) {
            if (reordered)
                reconstructed.seekp(std::streamoff(display) * frame.size());
            vic.detile_420(target, layout, readback, planar);
            const auto cpu = readback->map_cpu();
            for (unsigned row = 0; row < planar.height * 3 / 2; ++row)
                reconstructed.write(reinterpret_cast<const char *>(cpu.data() + row * planar.stride),
                                    planar.width);
            if (!reconstructed)
                throw std::runtime_error("could not save reconstructed picture");
        }
        std::cout << "picture=" << count << " intra=" << result.intra_macroblocks
                  << " inter=" << result.inter_macroblocks << " avg_qp=" << result.average_qp << '\n';
        if (!stream)
            throw std::runtime_error("could not save NVENC packet");
        ++count;
    } while (filename);
    stream.close();
    if (!stream || count == 0)
        throw std::runtime_error("missing encoded output");
    std::cout << "Encoded " << count << " NVENC picture(s)\n";
}

void encode_lossless(const char *node, const char *output, const char *filename,
                     const char *reconstruction_path, unsigned width, unsigned height, unsigned level)
{
    if (!filename || !reconstruction_path)
        throw std::invalid_argument("lossless probe requires NV24 input and reconstruction paths");
    const auto device = std::make_shared<tegra::DrmDevice>(node);
    tegra::Vic42 vic(device);
    tegra::NvencH264 encoder(device, width, height, true);
    const auto tiled = tegra::NvencH264::lossless_layout(width, height);
    const tegra::Linear444 source{tiled.width, tiled.height, (tiled.width + 255U) & ~255U,
                                 (2 * tiled.width + 255U) & ~255U, tegra::Pixel444::nv24};
    const tegra::Linear444 visible{width, height, source.stride, source.chroma_stride, source.format};
    const auto linear = std::make_shared<tegra::GemBuffer>(device, source.size());
    const auto readback = std::make_shared<tegra::GemBuffer>(device, visible.size());
    std::array<std::shared_ptr<tegra::GemBuffer>, 2> reconstruction;
    for (auto &surface : reconstruction)
        surface = std::make_shared<tegra::GemBuffer>(device, tegra::NvencH264::reconstruction_size(tiled));
    std::ifstream input(filename, std::ios::binary);
    std::ofstream coded(output, std::ios::binary), recon(reconstruction_path, std::ios::binary);
    if (!input || !coded || !recon)
        throw std::runtime_error("could not open lossless probe files");
    tegra::NvencIdrParameters parameters;
    parameters.headers = {width, height, level, 8, 8, 1, 1};
    parameters.headers.profile_idc = 244;
    parameters.headers.transform8x8 = true;
    parameters.qp = 0;
    std::vector<std::byte> frame(3 * width * height);
    unsigned count = 0;
    while (input.read(reinterpret_cast<char *>(frame.data()), frame.size())) {
        {
            auto pixels = linear->map_cpu();
            for (unsigned plane = 0; plane < 2; ++plane) {
                const auto offset = plane ? source.luma_size() : 0;
                const auto pitch = plane ? source.chroma_stride : source.stride;
                const auto *source_plane = frame.data() + plane * width * height;
                const auto unit = plane + 1;
                for (unsigned row = 0; row < source.height; ++row) {
                    const auto *from = source_plane + std::min(row, height - 1) * width * unit;
                    auto *to = pixels.data() + offset + row * pitch;
                    std::copy_n(from, width * unit, to);
                    for (unsigned x = width; x < source.width; ++x)
                        std::copy_n(from + (width - 1) * unit, unit, to + x * unit);
                }
            }
        }
        const auto &target = reconstruction[count & 1];
        const auto result = count % 8 ? encoder.encode_p(vic, linear, source, parameters, target)
                                      : encoder.encode_idr(vic, linear, source, parameters, target);
        coded.write(reinterpret_cast<const char *>(result.packet.data()), result.packet.size());
        vic.detile_444(target, {}, tiled, readback, visible, tegra::VicRect{0, 0, width - 1, height - 1});
        const auto pixels = readback->map_cpu();
        for (unsigned plane = 0; plane < 2; ++plane) {
            const auto offset = plane ? visible.luma_size() : 0;
            const auto pitch = plane ? visible.chroma_stride : visible.stride;
            for (unsigned row = 0; row < height; ++row)
                recon.write(reinterpret_cast<const char *>(pixels.data() + offset + row * pitch),
                            (plane + 1) * width);
        }
        std::cout << "picture=" << count << " intra=" << result.intra_macroblocks
                  << " inter=" << result.inter_macroblocks << " avg_qp=" << result.average_qp << '\n';
        ++count;
    }
    coded.close();
    recon.close();
    if (!input.eof() || input.gcount() != 0 || !count || !coded || !recon)
        throw std::runtime_error("incomplete lossless probe I/O");
}

unsigned number(std::string_view text)
{
    unsigned value;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end)
        throw std::invalid_argument("invalid NVENC geometry argument");
    return value;
}

}  // namespace

int main(int argc, char **argv)
{
    try {
        unsigned width = 320, height = 240, level = 21;
        int first = 3;
        if (argc >= 7 && std::string_view(argv[3]) == "--geometry") {
            width = number(argv[4]);
            height = number(argv[5]);
            level = number(argv[6]);
            first += 4;
        }
        unsigned profile = 77;
        bool transform8x8 = false, constrained_high = false;
        if (argc > first) {
            const std::string_view flag(argv[first]);
            if (flag == "--high" || flag == "--high-4x4" || flag == "--baseline" ||
                flag == "--constrained-high" || flag == "--lossless-444") {
                profile = flag == "--baseline" ? 66 : flag == "--lossless-444" ? 244 : 100;
                constrained_high = flag == "--constrained-high";
                transform8x8 = flag == "--high" || constrained_high;
                ++first;
            }
        }
        std::optional<tegra::NvencH264RateControl> rate;
        if (argc >= first + 7 && std::string_view(argv[first]) == "--rate-control") {
            const std::string_view mode(argv[first + 1]);
            const unsigned fps = number(argv[first + 5]);
            if ((mode != "cbr" && mode != "vbr") || !fps || fps > 240)
                throw std::invalid_argument("invalid rate control mode or frame rate");
            const auto control = mode == "cbr" ? tegra::NvencH264RateMode::cbr : tegra::NvencH264RateMode::vbr;
            rate = tegra::NvencH264RateControl{
                control, number(argv[first + 2]), number(argv[first + 3]),
                number(argv[first + 4]), fps * 256, number(argv[first + 6])};
            first += 7;
        }
        const int remaining = argc - first;
        const bool ip = (remaining == 2 || remaining == 3) && std::string_view(argv[first + 1]) == "--ip";
        const bool reordered = remaining == 3 && std::string_view(argv[first + 1]) == "--b";
        if (remaining < 0 || (remaining > 1 && !ip && !reordered) ||
            (rate && (!ip || profile == 244)) || (reordered && ((profile != 77 && profile != 100) || constrained_high))) {
            std::cerr << "usage: " << argv[0]
                      << " RENDER_NODE OUTPUT.264 [--geometry WIDTH HEIGHT LEVEL_IDC]"
                      << " [--high|--high-4x4|--baseline|--constrained-high|--lossless-444]"
                      << " [--rate-control cbr|vbr TARGET PEAK VBV FPS GOP] [INPUT [--ip [RECONSTRUCTION] | --b RECONSTRUCTION]]\n";
            return 2;
        }
        if (profile == 244) {
            encode_lossless(argv[1], argv[2], remaining ? argv[first] : nullptr,
                            remaining == 3 ? argv[first + 2] : nullptr, width, height, level);
            return 0;
        }
        encode(argv[1], argv[2], remaining ? argv[first] : nullptr, ip, reordered,
               remaining == 3 ? argv[first + 2] : nullptr, width, height, level, profile, transform8x8, constrained_high,
               rate);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
