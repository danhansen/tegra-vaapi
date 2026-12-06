#include "va_vp9_encode.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace tegra::va {
namespace {
template<class T>
VAStatus read_parameter(std::optional<T> &value, unsigned size, const std::vector<std::byte> &bytes)
{
    if (value || size != sizeof(T) || bytes.size() != sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    value.emplace();
    std::memcpy(&*value, bytes.data(), sizeof(T));
    return VA_STATUS_SUCCESS;
}
} // namespace

VAStatus Vp9EncodeInput::append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAEncSequenceParameterBufferType: return read_parameter(sequence, size, bytes);
    case VAEncPictureParameterBufferType: return read_parameter(picture, size, bytes);
    case VAEncMiscParameterBufferType: {
        if (size != sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterFrameRate) ||
            bytes.size() != size)
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        VAEncMiscParameterType misc{};
        std::memcpy(&misc, bytes.data(), sizeof(misc));
        if (misc != VAEncMiscParameterTypeFrameRate)
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        VAEncMiscParameterFrameRate rate{};
        std::memcpy(&rate, bytes.data() + sizeof(VAEncMiscParameterBuffer), sizeof(rate));
        const auto denominator = std::max(1U, rate.framerate >> 16);
        if (rate.framerate_flags.value || (rate.framerate & 0xffff) != 24 * denominator)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        return VA_STATUS_SUCCESS;
    }
    default: return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

Vp9EncodeParameters Vp9EncodeInput::finish(const VAEncSequenceParameterBufferVP9 &seq) const
{
    if (!picture)
        throw std::invalid_argument("missing VP9 encode picture");
    const auto &p = *picture;
    const auto &flags = p.pic_flags.bits;
    const auto &refs = p.ref_flags.bits;
    const bool key = !flags.frame_type;
    const auto width = p.frame_width_dst, height = p.frame_height_dst;
    if (!NvencVp9::supports_extent(width, height) || p.frame_width_src != width || p.frame_height_src != height ||
        seq.max_frame_width < width || seq.max_frame_height < height || seq.kf_auto ||
        seq.bits_per_second || seq.intra_period > 256)
        throw std::invalid_argument("unsupported VP9 CQP sequence or dimensions");
    if (!flags.show_frame || flags.intra_only || flags.allow_high_precision_mv || flags.mcomp_filter_type ||
        flags.reset_frame_context || flags.refresh_frame_context || flags.frame_context_idx ||
        flags.segmentation_enabled || flags.segmentation_temporal_update || flags.segmentation_update_map ||
        flags.lossless_mode || flags.comp_prediction_mode || flags.auto_segmentation || flags.super_frame_flag ||
        p.log2_tile_rows || p.log2_tile_columns || p.skip_frame_flag || p.number_skip_frames ||
        p.skip_frames_size || p.refresh_frame_flags != 0xff || !p.luma_ac_qindex ||
        p.luma_dc_qindex_delta || p.chroma_ac_qindex_delta || p.chroma_dc_qindex_delta ||
        p.sharpness_level || p.filter_level > 63)
        throw std::invalid_argument("unsupported VP9 encode picture tools or quantizer");
    if (refs.ref_frame_ctrl_l1 || refs.temporal_id || (!key && refs.force_kf) ||
        (key ? refs.ref_frame_ctrl_l0 != 0 : refs.ref_frame_ctrl_l0 != 1 || refs.ref_last_idx != 0))
        throw std::invalid_argument("VP9 encoder accepts only the preceding LAST reference");
    // The driver supplies the error-resilient header because the firmware
    // inter path uses that reference and probability-context policy.
    return {width, height, key, p.filter_level, p.luma_ac_qindex};
}

} // namespace tegra::va
