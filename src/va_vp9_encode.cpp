#include "va_vp9_encode.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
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
template<class T>
VAStatus read_misc(std::optional<T> &value, const std::vector<std::byte> &bytes)
{
    constexpr auto offset = sizeof(VAEncMiscParameterBuffer);
    if (value || bytes.size() != offset + sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    value.emplace();
    std::memcpy(&*value, bytes.data() + offset, sizeof(T));
    return VA_STATUS_SUCCESS;
}
} // namespace

VAStatus Vp9EncodeInput::append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAEncSequenceParameterBufferType: return read_parameter(sequence, size, bytes);
    case VAEncPictureParameterBufferType: return read_parameter(picture, size, bytes);
    case VAEncMiscParameterBufferType: {
        VAEncMiscParameterType misc{};
        if (size != bytes.size() || size < sizeof(VAEncMiscParameterBuffer))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        std::memcpy(&misc, bytes.data(), sizeof(misc));
        if (misc == VAEncMiscParameterTypeRateControl)
            return read_misc(rate_control, bytes);
        if (misc == VAEncMiscParameterTypeHRD)
            return read_misc(hrd, bytes);
        if (misc != VAEncMiscParameterTypeFrameRate)
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        std::optional<VAEncMiscParameterFrameRate> rate;
        if (frame_rate || read_misc(rate, bytes) != VA_STATUS_SUCCESS)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        const auto denominator = std::max(1U, rate->framerate >> 16);
        const auto numerator = rate->framerate & 0xffff;
        if (rate->framerate_flags.value || !numerator || numerator > 240U * denominator)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        frame_rate = rate->framerate;
        return VA_STATUS_SUCCESS;
    }
    default: return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

Vp9EncodeParameters Vp9EncodeInput::finish(const VAEncSequenceParameterBufferVP9 &seq, unsigned mode,
    const std::optional<unsigned> &previous_frame_rate,
    const std::optional<VAEncMiscParameterRateControl> &previous_rate,
    const std::optional<VAEncMiscParameterHRD> &previous_hrd) const
{
    if (!picture)
        throw std::invalid_argument("missing VP9 encode picture");
    const auto &p = *picture;
    const auto &flags = p.pic_flags.bits;
    const auto &refs = p.ref_flags.bits;
    const bool key = !flags.frame_type;
    const bool bitrate = mode == VA_RC_CBR || mode == VA_RC_VBR;
    const auto width = p.frame_width_dst, height = p.frame_height_dst;
    if (!NvencVp9::supports_extent(width, height) || p.frame_width_src != width || p.frame_height_src != height ||
        seq.max_frame_width < width || seq.max_frame_height < height || seq.kf_auto ||
        (!bitrate && (seq.bits_per_second || rate_control || hrd)) || seq.intra_period > 256)
        throw std::invalid_argument("unsupported VP9 encode sequence or dimensions");
    if (!flags.show_frame || flags.intra_only || flags.allow_high_precision_mv || flags.mcomp_filter_type ||
        flags.reset_frame_context || flags.refresh_frame_context || flags.frame_context_idx ||
        flags.segmentation_enabled || flags.segmentation_temporal_update || flags.segmentation_update_map ||
        flags.lossless_mode || flags.comp_prediction_mode || flags.auto_segmentation || flags.super_frame_flag ||
        p.log2_tile_rows || p.log2_tile_columns || p.skip_frame_flag || p.number_skip_frames ||
        p.skip_frames_size || p.refresh_frame_flags != 0xff || (!bitrate && !p.luma_ac_qindex) ||
        p.luma_dc_qindex_delta || p.chroma_ac_qindex_delta || p.chroma_dc_qindex_delta ||
        p.sharpness_level > 7 || p.filter_level > 63)
        throw std::invalid_argument("unsupported VP9 encode picture tools or quantizer");
    if (refs.ref_frame_ctrl_l1 || refs.temporal_id || (!key && refs.force_kf) ||
        (key ? refs.ref_frame_ctrl_l0 != 0 : refs.ref_frame_ctrl_l0 != 1 || refs.ref_last_idx != 0))
        throw std::invalid_argument("VP9 encoder accepts only the preceding LAST reference");
    // The driver supplies the error-resilient header because the firmware
    // inter path uses that reference and probability-context policy.
    Vp9EncodeParameters result{width, height, key, p.filter_level, p.luma_ac_qindex, p.sharpness_level};
    if (!bitrate)
        return result;

    const bool variable = mode == VA_RC_VBR;
    VAEncMiscParameterRateControl fallback{};
    fallback.bits_per_second = seq.bits_per_second;
    fallback.target_percentage = 100;
    const auto delta = rate_control ? *rate_control : previous_rate.value_or(fallback);
    const auto hrd_control = hrd ? hrd : previous_hrd;
    constexpr unsigned supported_flags = 1U | (2U << 3); // Reset and disabled block-level rate control.
    const auto peak = delta.bits_per_second;
    if ((variable && (!delta.target_percentage || delta.target_percentage > 100)) ||
        peak < 1000 || peak > 140'000'000 || delta.basic_unit_size || delta.target_frame_size ||
        delta.initial_qp || (delta.rc_flags.value & ~supported_flags))
        throw std::invalid_argument("unsupported VP9 rate-control parameters");
    const auto target = variable ? unsigned(std::uint64_t(peak) * delta.target_percentage / 100) : peak;
    const auto capacity = hrd_control && hrd_control->buffer_size ? hrd_control->buffer_size :
        delta.window_size ? std::uint64_t(peak) * delta.window_size / 1000 : 2ULL * peak;
    const auto fullness = hrd_control && hrd_control->buffer_size ? hrd_control->initial_buffer_fullness : capacity / 2;
    const auto min_quantizer = delta.min_qp ? delta.min_qp : 2U;
    const auto max_quantizer = delta.max_qp ? delta.max_qp : 63U;
    if (target < 1000 || !capacity || capacity > std::numeric_limits<unsigned>::max() || fullness > capacity ||
        min_quantizer > max_quantizer || max_quantizer > 63)
        throw std::invalid_argument("invalid VP9 bitrate buffer or quantizer bounds");
    result.rate = Vp9RateSettings{target, peak, unsigned(capacity), unsigned(fullness),
        frame_rate.value_or(previous_frame_rate.value_or(24)), min_quantizer, max_quantizer, variable};
    result.reset_rate = rate_control && rate_control->rc_flags.bits.reset;
    return result;
}

} // namespace tegra::va
