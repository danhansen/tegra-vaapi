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
    std::optional<VAEncMiscParameterRateControl> rate_control;
    std::optional<VAEncMiscParameterHRD> hrd;
    std::optional<VAEncPackedHeaderParameterBuffer> packed_parameter;
    H264PackedHeaders packed;
    H264PackedPrefix prefix;

    VAStatus append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes,
                    unsigned packed_modes, unsigned rc_mode);
    NvencIdrParameters finish(const VAEncSequenceParameterBufferH264 &seq, VAProfile profile,
                              unsigned coded_width, unsigned coded_height,
                              std::optional<std::uint32_t> previous_rate, unsigned packed_modes,
                              const H264PackedHeaders &previous_headers) const;
};

NvencH264RateControl h264_rate_control(unsigned rc_mode, const VAEncSequenceParameterBufferH264 &sequence,
                                      const H264Headers &headers, const VAEncMiscParameterRateControl &rate,
                                      const std::optional<VAEncMiscParameterHRD> &hrd);

}  // namespace tegra::va
