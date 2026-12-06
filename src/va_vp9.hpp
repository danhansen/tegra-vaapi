#pragma once

#include "nvdec_vp9.hpp"

#include <va/va.h>
#include <va/va_dec_vp9.h>

namespace tegra::va {

struct Vp9DecodeData {
    VADecPictureParameterBufferVP9 parameters{};
    std::array<VASurfaceID, 3> references;
    std::vector<std::byte> packet;
    std::uint64_t id = 0;

    void check_header(const Vp9Frame &frame) const;
};

struct Vp9Input {
    std::optional<VADecPictureParameterBufferVP9> parameters;
    std::optional<VASliceParameterBufferVP9> slice;
    std::vector<std::byte> packet;

    VAStatus append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes);
    std::array<VASurfaceID, 3> references() const;
    Vp9DecodeData finish(VAProfile profile, unsigned width, unsigned height);

private:
    unsigned control_offset_ = 0;
    bool complete_ = false;
};

} // namespace tegra::va
