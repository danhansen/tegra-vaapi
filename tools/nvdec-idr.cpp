#include "nvdec_h264.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

std::vector<unsigned char> read_file(const char *path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error(std::string("could not read ") + path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

tegra::H264SliceStream idr_slices(const std::vector<unsigned char> &annex_b)
{
    tegra::H264Slices picture(4 * 1024 * 1024, 255);
    std::size_t nal = 0;
    bool have_nal = false;
    const auto append = [&](std::size_t end) {
        if (have_nal && nal < end && (annex_b[nal] & 31) == 5)
            picture.append(tegra::SlicePiece::complete,
                           reinterpret_cast<const std::byte *>(annex_b.data()),
                           annex_b.size(), nal, end - nal);
    };
    std::size_t zero_run = 0;
    for (std::size_t index = 0; index < annex_b.size(); ++index) {
        const auto byte = annex_b[index];
        if (byte == 1 && zero_run >= 2) {
            append(index - zero_run);
            nal = index + 1;
            have_nal = true;
        }
        zero_run = byte == 0 ? zero_run + 1 : 0;
    }
    append(annex_b.size() - zero_run);
    return picture.finish();
}

tegra::H264Controls fixture_parameters(std::string_view profile, const tegra::H264SliceStream &stream)
{
    tegra::H264Controls parameters;
    parameters.ref_l0_minus1 = 2;
    parameters.initial_qp_minus26 = -8;
    parameters.chroma_qp_offset = parameters.second_chroma_qp_offset = -2;
    std::size_t expected = 38373;
    if (profile == "main" || profile == "high") {
        parameters.cabac = true;
        parameters.poc_type = 0;
        parameters.log2_poc_minus4 = 2;
        parameters.weighted_pred = true;
        parameters.weighted_bipred = 2;
        parameters.transform8x8 = profile == "high";
        expected = profile == "high" ? 33809 : 33877;
    } else if (profile != "baseline") {
        throw std::invalid_argument("expected baseline, main, or high fixture profile");
    }
    if (stream.offsets.size() != 2 || stream.bytes.size() != expected)
        throw std::runtime_error("IDR fixture does not match the selected profile");
    return parameters;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 5 && argc != 6) {
        std::fprintf(stderr, "usage: %s PROFILE IDR_ANNEX_B SOFTWARE_NV12 DIRECT_NV12 [DRM_NODE]\n", argv[0]);
        return 2;
    }
    try {
        std::ifstream soc_id("/sys/devices/soc0/soc_id");
        unsigned soc = 0;
        if (!(soc_id >> soc) || soc != 25)
            throw std::runtime_error("this probe requires Tegra194");

        const auto stream = idr_slices(read_file(argv[2]));
        const auto expected = read_file(argv[3]);
        constexpr tegra::Nv12Layout layout{1280, 720, 1280};
        if (expected.size() != layout.size())
            throw std::runtime_error("software NV12 oracle has an unexpected size");
        const auto parameters = fixture_parameters(argv[1], stream);

        auto device = std::make_shared<tegra::DrmDevice>(argc == 6 ? argv[5] : "/dev/dri/renderD128");
        tegra::NvdecH264 decoder(device);
        tegra::H264Picture picture;
        picture.controls = parameters;
        const auto decoded = decoder.decode(stream, picture);
        std::printf("NVDEC completed %u macroblocks with no reported errors\n", decoded.macroblocks);
        tegra::Vic42 vic(device);
        auto linear = std::make_shared<tegra::GemBuffer>(device, layout.size());
        vic.detile_420(decoded.pixels, decoded.layout, linear, layout);
        const auto map = linear->map_cpu();
        std::ofstream output(argv[4], std::ios::binary);
        output.write(reinterpret_cast<const char *>(map.data()), expected.size());
        output.close();
        if (!output)
            throw std::runtime_error("could not save the direct NV12 picture");

        const auto *actual = reinterpret_cast<const unsigned char *>(map.data());
        unsigned differences[3]{};
        for (std::size_t index = 0; index < expected.size(); ++index) {
            if (actual[index] != expected[index]) {
                const unsigned plane = index < layout.stride * layout.height ? 0 : 1 + (index & 1);
                ++differences[plane];
            }
        }
        std::printf("NV12 comparison: Y=%u U=%u V=%u differing samples\n",
                    differences[0], differences[1], differences[2]);
        return (differences[0] || differences[1] || differences[2]) ? 1 : 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
