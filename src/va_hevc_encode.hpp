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
    std::optional<std::uint32_t> frame_rate;

    VAStatus append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes);
    HevcEncodeParameters finish(const VAEncSequenceParameterBufferHEVC &seq, NvencHevcFormat format,
                                unsigned width, unsigned height, unsigned previous_rate) const;
};

}  // namespace tegra::va
