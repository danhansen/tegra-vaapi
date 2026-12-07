#include "nvenc_hevc.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace {

using Clock = std::chrono::steady_clock;
using tegra::GemBuffer;
using tegra::Nv12Layout;

constexpr Nv12Layout visible{854, 478, 1792, 0, 0, 480};
constexpr Nv12Layout coded{864, 480, 1792};
constexpr unsigned iterations = 64;
constexpr unsigned packed_pitch = visible.width * 2;

std::byte pattern(unsigned plane, unsigned byte, unsigned row, unsigned seed)
{
    return std::byte((plane * 39 + byte * 7 + row * 31 + seed * 11) % 239);
}

std::vector<std::byte> input_pixels(unsigned seed)
{
    std::vector<std::byte> pixels(packed_pitch * visible.height * 3 / 2);
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto offset = plane * packed_pitch * visible.height;
        for (unsigned y = 0; y < (visible.height >> plane); ++y)
            for (unsigned x = 0; x < packed_pitch; ++x)
                pixels[offset + y * packed_pitch + x] = pattern(plane, x, y, seed);
    }
    return pixels;
}

void verify(GemBuffer &buffer, unsigned seed)
{
    auto pixels = buffer.map_cpu(GemBuffer::CpuAccess::read);
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto offset = plane ? coded.uv_offset() : coded.luma_offset;
        const auto group = 2U << plane;
        const auto last = (visible.height >> plane) - 1;
        for (unsigned y = 0; y < (coded.height >> plane); ++y) {
            for (unsigned x = 0; x < 2 * coded.width; ++x) {
                const auto byte = x < 2 * visible.width ? x : 2 * visible.width - group + x % group;
                if (pixels.data()[offset + y * coded.stride + x] != pattern(plane, byte, std::min(y, last), seed))
                    throw std::runtime_error("P010 CPU staging changed a visible or padded sample");
            }
        }
    }
    pixels.finish();
}

void measure(const char *label, GemBuffer &input, GemBuffer &output, unsigned seed)
{
    const auto pixels = input_pixels(seed);
    Clock::duration upload{}, padding{};
    for (unsigned frame = 0; frame < iterations; ++frame) {
        const auto start = Clock::now();
        auto upload_map = input.map_cpu(GemBuffer::CpuAccess::write);
        for (unsigned plane = 0; plane < 2; ++plane) {
            auto *dest = upload_map.data() + (plane ? visible.uv_offset() : visible.luma_offset);
            const auto *source = pixels.data() + plane * packed_pitch * visible.height;
            for (unsigned y = 0; y < (visible.height >> plane); ++y)
                std::memcpy(dest + y * visible.stride, source + y * packed_pitch, packed_pitch);
        }
        upload_map.finish();

        const auto uploaded = Clock::now();
        auto from = input.map_cpu(GemBuffer::CpuAccess::read);
        auto to = output.map_cpu(GemBuffer::CpuAccess::write);
        tegra::copy_hevc_420_edges(from.data(), input.size(), visible,
                                  to.data(), output.size(), coded, true, true);
        to.finish();
        from.finish();
        const auto finished = Clock::now();
        upload += uploaded - start;
        padding += finished - uploaded;
    }
    verify(output, seed);
    using Milliseconds = std::chrono::duration<double, std::milli>;
    std::printf("%s\t%.6f\t%.6f\n", label, Milliseconds(upload).count() / iterations,
                Milliseconds(padding).count() / iterations);
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s DRM_RENDER_NODE\n", argv[0]);
        return 2;
    }
    try {
        const auto device = std::make_shared<tegra::DrmDevice>(argv[1]);
        auto ordinary = std::make_shared<GemBuffer>(device, visible.size());
        auto cached = std::make_shared<GemBuffer>(device, visible.size(), GemBuffer::Usage::cpu_read);
        auto output = std::make_shared<GemBuffer>(device, coded.size());
        std::printf("# %u frames per trial, %ux%u to %ux%u, no media engine jobs\n",
                    iterations, visible.width, visible.height, coded.width, coded.height);
        std::puts("source_policy\tupload_ms_per_frame\tpadding_ms_per_frame");
        for (unsigned trial = 0; trial < 8; ++trial) {
            // Alternate which policy runs first in each pair.
            const bool use_cache = trial % 4 == 1 || trial % 4 == 2;
            measure(use_cache ? "cacheable-preferred" : "general",
                    use_cache ? *cached : *ordinary, *output, trial);
        }
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
