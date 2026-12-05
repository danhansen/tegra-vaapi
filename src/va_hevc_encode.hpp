#pragma once

#include "nvenc_hevc.hpp"

#include <va/va.h>
#include <va/va_enc_hevc.h>

namespace tegra::va {

struct HevcEncodeParameters {
    unsigned width, height, level, qp, poc;
};

struct HevcEncodeInput {
    std::optional<VAEncSequenceParameterBufferHEVC> sequence;
    std::optional<VAEncPictureParameterBufferHEVC> picture;
    std::optional<VAEncSliceParameterBufferHEVC> slice;
    bool frame_rate_seen = false;

    VAStatus append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes);
    HevcEncodeParameters finish(const VAEncSequenceParameterBufferHEVC &seq, Pixel420 format,
                                unsigned width, unsigned height) const;
};

}  // namespace tegra::va
