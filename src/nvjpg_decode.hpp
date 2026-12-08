#pragma once

#include "jpeg_decode.hpp"
#include "gem.hpp"

namespace tegra {

using NvjpgDecodeSetup = std::array<std::byte, 4096>;

struct NvjpgDecodeLayout {
    unsigned width, height, y_pitch, uv_pitch, chroma_width, chroma_height;
    JpegSampling sampling;
};

struct NvjpgDecoded {
    NvjpgDecodeLayout layout;
    std::shared_ptr<GemBuffer> y, u, v;
    // Alternative to the planar outputs above: Y and interleaved UV in one GEM.
    std::shared_ptr<GemBuffer> nv12{};
};

NvjpgDecodeLayout nvjpg_decode_layout(const JpegDecodeImage &image);
NvjpgDecodeSetup nvjpg_decode_setup(const JpegDecodeImage &image);

class NvjpgDecoder {
public:
    explicit NvjpgDecoder(std::shared_ptr<const DrmDevice> device) : device_(std::move(device)) {}

    NvjpgDecoded decode(const std::vector<std::byte> &packet, const JpegDecodeImage &image,
                        std::size_t nv12_uv_offset = 0);

private:
    std::shared_ptr<const DrmDevice> device_;
};

} // namespace tegra
