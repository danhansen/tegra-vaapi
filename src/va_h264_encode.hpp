#pragma once

#include "nvenc_h264.hpp"

#include <va/va.h>
#include <va/va_enc_h264.h>

namespace tegra::va {

struct H264EncodeInput {
    std::optional<VAEncSequenceParameterBufferH264> sequence;
    std::optional<VAEncPictureParameterBufferH264> picture;
    std::optional<VAEncSliceParameterBufferH264> slice;

    VAStatus append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes);
    NvencIdrParameters finish(const VAEncSequenceParameterBufferH264 &seq,
                              unsigned coded_width, unsigned coded_height) const;
};

}  // namespace tegra::va
