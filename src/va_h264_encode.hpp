#pragma once

#include "nvenc_h264.hpp"

#include <va/va.h>
#include <va/va_enc_h264.h>

namespace tegra::va {

// VAProfileH264High444Predictive was added after the installed VA-API 1.24 headers.
inline constexpr auto h264_high444_profile = static_cast<VAProfile>(41);

struct H264EncodeInput {
    std::optional<VAEncSequenceParameterBufferH264> sequence;
    std::optional<VAEncPictureParameterBufferH264> picture;
    std::optional<VAEncSliceParameterBufferH264> slice;
    std::optional<std::uint32_t> frame_rate;
    std::optional<VAEncPackedHeaderParameterBuffer> packed_parameter;
    H264PackedHeaders packed;

    VAStatus append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes,
                    unsigned packed_modes);
    NvencIdrParameters finish(const VAEncSequenceParameterBufferH264 &seq, VAProfile profile,
                              unsigned coded_width, unsigned coded_height,
                              std::optional<std::uint32_t> previous_rate, unsigned packed_modes,
                              const H264PackedHeaders &previous_headers) const;
};

}  // namespace tegra::va
