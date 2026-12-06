#include "va_vp8.hpp"

#include <cstring>
#include <stdexcept>

namespace tegra::va {
namespace {

template<class T>
VAStatus read_record(std::optional<T> &field, unsigned size, const std::vector<std::byte> &bytes)
{
    if (field || size != sizeof(T) || bytes.size() != sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    T value{};
    std::memcpy(&value, bytes.data(), sizeof(value));
    field = value;
    return VA_STATUS_SUCCESS;
}

template<class T>
VAStatus accept_derived_record(bool &seen, unsigned size, const std::vector<std::byte> &bytes)
{
    if (seen || size != sizeof(T) || bytes.size() != sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    // NVDEC decodes the complete Boolean header, so its internal
    // probabilities and quantizers come from the original payload.
    seen = true;
    return VA_STATUS_SUCCESS;
}

}  // namespace

VAStatus Vp8Input::append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAPictureParameterBufferType:
        return read_record(parameters, element_size, bytes);
    case VASliceParameterBufferType:
        return read_record(slice, element_size, bytes);
    case VAProbabilityBufferType:
        return accept_derived_record<VAProbabilityDataBufferVP8>(probability_seen, element_size, bytes);
    case VAIQMatrixBufferType:
        return accept_derived_record<VAIQMatrixBufferVP8>(iq_seen, element_size, bytes);
    case VASliceDataBufferType: {
        if (!slice || !partitions.empty() || slice->slice_data_flag != VA_SLICE_DATA_FLAG_ALL)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        const std::size_t offset = slice->slice_data_offset;
        const std::size_t size = slice->slice_data_size;
        if (!size || size > NvdecVp8::max_packet_bytes ||
            offset > bytes.size() || size > bytes.size() - offset)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        partitions.assign(bytes.begin() + offset, bytes.begin() + offset + size);
        return VA_STATUS_SUCCESS;
    }
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

std::array<VASurfaceID, 3> Vp8Input::references() const
{
    const auto &picture = parameters.value();
    if (!picture.pic_fields.bits.key_frame)
        return {VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    return {picture.golden_ref_frame, picture.alt_ref_frame, picture.last_ref_frame};
}

Vp8DecodeData Vp8Input::finish(unsigned width, unsigned height)
{
    if (!parameters || !slice || partitions.empty())
        throw std::invalid_argument("incomplete VA VP8 picture");
    const auto &p = *parameters;
    const auto &f = p.pic_fields.bits;
    const auto &s = *slice;
    if (p.frame_width != width || p.frame_height != height ||
        !NvdecVp8::supports_extent(width, height) || p.bool_coder_ctx.count > 7)
        throw std::invalid_argument("invalid VA VP8 picture dimensions or Boolean context");

    const auto control = std::uint64_t(s.partition_size[0]) + (std::uint64_t(s.macroblock_offset) + 7) / 8;
    if (!control || control > 0x7ffff)
        throw std::invalid_argument("invalid VA VP8 control partition size");
    const auto frame = parse_vp8_partitions(partitions, {width, height}, !f.key_frame, f.version, control);
    if (s.num_of_partitions != frame.token_count + 1)
        throw std::invalid_argument("VA VP8 partition count differs from the coded header");
    for (unsigned token = 0; token < frame.token_count; ++token)
        if (s.partition_size[token + 1] != frame.tokens[token].bytes)
            throw std::invalid_argument("VA VP8 token size differs from the coded partition layout");

    if (bool(f.segmentation_enabled) != frame.segmented ||
        (frame.segmented && (bool(f.update_mb_segmentation_map) != frame.update_segment_map ||
                             bool(f.update_segment_feature_data) != frame.update_segment_features)) ||
        bool(f.filter_type) != frame.simple_filter || f.sharpness_level != frame.sharpness ||
        bool(f.loop_filter_adj_enable) != frame.adjust_loop_filter ||
        (frame.adjust_loop_filter && bool(f.mode_ref_lf_delta_update) != frame.update_loop_filter) ||
        (!frame.key && (bool(f.sign_bias_golden) != frame.golden_sign_bias ||
                        bool(f.sign_bias_alternate) != frame.alternate_sign_bias)))
        throw std::invalid_argument("VA VP8 picture metadata differs from the coded control partition");
    return {frame, references(), std::move(partitions)};
}

}  // namespace tegra::va
