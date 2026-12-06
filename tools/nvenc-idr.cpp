#include "nvenc_h264.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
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

void encode(const char *node, const char *output, const char *filename, bool ip,
            const char *reconstruction_path, unsigned width, unsigned height, unsigned level,
            unsigned profile, bool transform8x8, bool constrained_high)
{
    const auto device = std::make_shared<tegra::DrmDevice>(node);
    const auto layout = tegra::NvencH264::input_layout(width, height);
    const tegra::Nv12Layout planar{layout.width, layout.height, (layout.width + 255U) & ~255U};
    const auto linear = std::make_shared<tegra::GemBuffer>(device, planar.size());
    tegra::Vic42 vic(device);
    tegra::NvencH264 encoder(device, width, height);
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
    std::array<std::shared_ptr<tegra::GemBuffer>, 2> reconstruction;
    if (ip) {
        parameters.headers.max_references = 1;
        parameters.headers.default_l0_references = 1;
        for (auto &surface : reconstruction)
            surface = std::make_shared<tegra::GemBuffer>(device, tegra::NvencH264::reconstruction_size(layout));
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
        if (filename) {
            input.read(reinterpret_cast<char *>(frame.data()), frame.size());
            if (input.gcount() == 0 && input.eof())
                break;
            if (!input)
                throw std::runtime_error("incomplete NV12 input picture");
        }
        upload(linear, planar, frame);
        const auto &target = reconstruction[count & 1];
        const auto result = ip && count % 8 != 0
            ? encoder.encode_p(vic, linear, planar, parameters, target)
            : encoder.encode_idr(vic, linear, planar, parameters, target);
        stream.write(reinterpret_cast<const char *>(result.packet.data()), result.packet.size());
        if (readback) {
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
                flag == "--constrained-high") {
                profile = flag == "--baseline" ? 66 : 100;
                constrained_high = flag == "--constrained-high";
                transform8x8 = flag == "--high" || constrained_high;
                ++first;
            }
        }
        const int remaining = argc - first;
        const bool ip = (remaining == 2 || remaining == 3) && std::string_view(argv[first + 1]) == "--ip";
        if (remaining < 0 || (remaining > 1 && !ip)) {
            std::cerr << "usage: " << argv[0]
                      << " RENDER_NODE OUTPUT.264 [--geometry WIDTH HEIGHT LEVEL_IDC]"
                      << " [--high|--high-4x4|--baseline|--constrained-high] [INPUT.nv12 [--ip [RECONSTRUCTION.nv12]]]\n";
            return 2;
        }
        encode(argv[1], argv[2], remaining ? argv[first] : nullptr, ip,
               remaining == 3 ? argv[first + 2] : nullptr, width, height, level, profile, transform8x8, constrained_high);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
