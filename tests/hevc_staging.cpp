#include "nvenc_hevc.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

namespace {
using tegra::Nv12Layout;
using tegra::copy_hevc_420_edges;

constexpr std::byte untouched{0xf0};
constexpr std::byte vic_copy{0xf1};

std::byte pattern(unsigned plane, unsigned byte, unsigned row)
{
    return std::byte((plane * 39 + byte * 7 + row * 31) % 239);
}

void check_padding(Nv12Layout visible, Nv12Layout coded, unsigned bytes_per_sample, bool copy_visible)
{
    std::vector<std::byte> input(visible.size(), untouched);
    std::vector<std::byte> actual(coded.size(), untouched);
    auto expected = actual;
    const unsigned visible_bytes = visible.width * bytes_per_sample;

    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto from = plane ? visible.uv_offset() : visible.luma_offset;
        const auto to = plane ? coded.uv_offset() : coded.luma_offset;
        const unsigned visible_rows = visible.height >> plane;
        const unsigned group = bytes_per_sample << plane;
        for (unsigned y = 0; y < visible_rows; ++y) {
            for (unsigned x = 0; x < visible_bytes; ++x)
                input[from + y * visible.stride + x] = pattern(plane, x, y);
            if (!copy_visible)
                std::fill_n(actual.begin() + to + y * coded.stride, visible_bytes, vic_copy);
        }

        for (unsigned y = 0; y < (coded.height >> plane); ++y) {
            for (unsigned x = 0; x < coded.width * bytes_per_sample; ++x) {
                const unsigned source_byte = x < visible_bytes ? x : visible_bytes - group + x % group;
                expected[to + y * coded.stride + x] = !copy_visible && y < visible_rows && x < visible_bytes
                    ? vic_copy : pattern(plane, source_byte, std::min(y, visible_rows - 1));
            }
        }
    }

    copy_hevc_420_edges(input.data(), input.size(), visible, actual.data(), actual.size(),
                        coded, bytes_per_sample == 2, copy_visible);
    CHECK(actual == expected);

    std::fill(actual.begin(), actual.end(), untouched);
    for (const bool short_input : {false, true}) {
        try {
            copy_hevc_420_edges(input.data(), input.size() - short_input, visible,
                                actual.data(), actual.size() - !short_input, coded,
                                bytes_per_sample == 2, copy_visible);
            CHECK(false);
        } catch (const std::invalid_argument &) {
            CHECK(std::all_of(actual.begin(), actual.end(), [](std::byte byte) { return byte == untouched; }));
        }
    }
}
void check_prepared_420(unsigned width, unsigned height, bool high_depth)
{
    const auto coded = tegra::NvencHevc::source_layout_420(width, height,
        high_depth ? tegra::Pixel420::p010 : tegra::Pixel420::nv12);
    Nv12Layout visible{width, height, coded.stride, 0, coded.uv_offset()};
    if (high_depth)
        visible.align_plane_rows();
    const unsigned pitch = (high_depth ? 2 : 1) * width;
    std::vector<std::byte> image(std::size_t(pitch) * height * 3 / 2);
    std::vector<std::byte> vpp(coded.size(), untouched);
    auto upload = vpp;
    auto expected = vpp;
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto image_offset = plane ? std::size_t(pitch) * height : 0;
        const auto device_offset = plane ? coded.uv_offset() : 0;
        for (unsigned y = 0; y < (height >> plane); ++y)
            for (unsigned x = 0; x < pitch; ++x)
                vpp[device_offset + y * coded.stride + x] =
                    image[image_offset + y * pitch + x] = pattern(plane, x, y);
    }
    // The former two-buffer path is the oracle, including untouched pitch bytes.
    copy_hevc_420_edges(vpp.data(), vpp.size(), visible, expected.data(), expected.size(), coded, high_depth, true);
    tegra::copy_hevc_420_upload(image.data(), pitch, width, height, upload.data(), coded, high_depth);
    CHECK(upload == expected);
    copy_hevc_420_edges(vpp.data(), vpp.size(), visible, vpp.data(), vpp.size(), coded, high_depth, false);
    CHECK(vpp == expected);
}
}  // namespace

int main()
{
    for (bool high_depth : {false, true}) {
        check_prepared_420(854, 478, high_depth);
        check_prepared_420(1920, 1080, high_depth);
    }
    // Captured Main10 surface pitches with both right and bottom padding.
    check_padding({854, 478, 1792}, {864, 480, 1792}, 2, true);
    // Distinct plane offsets, byte pitches, and no right padding.
    check_padding({320, 238, 768, 256, 184320}, {320, 256, 1024, 512, 263168}, 2, true);
    // 8-bit VIC-copy path with both edges extended.
    check_padding({318, 238, 512}, {320, 256, 512}, 1, false);
    // Main10 VIC-copy path with only the right edge extended.
    check_padding({854, 480, 1792}, {864, 480, 1792}, 2, false);
}
