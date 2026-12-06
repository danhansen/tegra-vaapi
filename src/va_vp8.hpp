#pragma once

#include "nvdec_vp8.hpp"

#include <va/va.h>
#include <va/va_dec_vp8.h>

namespace tegra::va {

struct Vp8DecodeData {
    Vp8Frame frame;
    std::array<VASurfaceID, 3> references;
    std::vector<std::byte> partitions;
    std::uint64_t id = 0;
};

struct Vp8Input {
    std::optional<VAPictureParameterBufferVP8> parameters;
    std::optional<VASliceParameterBufferVP8> slice;
    std::vector<std::byte> partitions;
    bool probability_seen = false;
    bool iq_seen = false;

    VAStatus append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes);
    std::array<VASurfaceID, 3> references() const;
    Vp8DecodeData finish(unsigned width, unsigned height);
};

}  // namespace tegra::va
