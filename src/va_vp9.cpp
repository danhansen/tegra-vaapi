#include "va_vp9.hpp"
#include "vp9_header.hpp"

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
}

VAStatus Vp9Input::append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAPictureParameterBufferType:
        return read_record(parameters, element_size, bytes);
    case VASliceParameterBufferType:
        if (complete_)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        return read_record(slice, element_size, bytes);
    case VASliceDataBufferType: {
        if (!slice || complete_)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        const auto flag = slice->slice_data_flag;
        const bool first = packet.empty();
        if (first ? flag != VA_SLICE_DATA_FLAG_ALL && flag != VA_SLICE_DATA_FLAG_BEGIN
                  : flag != VA_SLICE_DATA_FLAG_MIDDLE && flag != VA_SLICE_DATA_FLAG_END)
            return VA_STATUS_ERROR_INVALID_PARAMETER;

        // The initial offset points into the first partition, so retain the
        // preceding uncompressed header. Continuations carry bytes of the
        // same frame starting at their buffer offset.
        const std::size_t offset = first ? 0 : slice->slice_data_offset;
        const std::size_t size = slice->slice_data_size;
        if (!size || offset > bytes.size() || size > bytes.size() - offset ||
            size > NvdecVp9::max_frame_bytes - packet.size())
            return VA_STATUS_ERROR_INVALID_PARAMETER;

        const auto begin = bytes.begin() + offset;
        packet.insert(packet.end(), begin, begin + size);
        if (first)
            control_offset_ = slice->slice_data_offset;
        complete_ = flag == VA_SLICE_DATA_FLAG_ALL || flag == VA_SLICE_DATA_FLAG_END;
        slice.reset();
        return VA_STATUS_SUCCESS;
    }
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

std::array<VASurfaceID, 3> Vp9Input::references() const
{
    const auto &picture = parameters.value();
    const auto &f = picture.pic_fields.bits;
    if (!f.frame_type || f.intra_only)
        return {VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    return {picture.reference_frames[f.last_ref_frame],
            picture.reference_frames[f.golden_ref_frame],
            picture.reference_frames[f.alt_ref_frame]};
}

Vp9DecodeData Vp9Input::finish(VAProfile profile, unsigned width, unsigned height)
{
    if (!parameters || !complete_)
        throw std::invalid_argument("incomplete VA VP9 picture");
    const auto &p = *parameters;
    const auto &f = p.pic_fields.bits;
    const bool high_depth = profile == VAProfileVP9Profile2;
    if ((profile != VAProfileVP9Profile0 && !high_depth) ||
        p.profile != (high_depth ? 2U : 0U) ||
        (high_depth ? p.bit_depth != 10U && p.bit_depth != 12U : p.bit_depth != 8U) ||
        p.frame_width != width || p.frame_height != height ||
        f.subsampling_x != 1 || f.subsampling_y != 1 ||
        !p.frame_header_length_in_bytes || !p.first_partition_size ||
        (control_offset_ && control_offset_ != p.frame_header_length_in_bytes) ||
        std::size_t(p.frame_header_length_in_bytes) + p.first_partition_size >= packet.size())
        throw std::invalid_argument("VA VP9 requires one complete 4:2:0 coded picture");
    return {p, references(), std::move(packet)};
}

void Vp9DecodeData::check_header(const Vp9Frame &frame) const
{
    const auto &p = parameters;
    const auto &f = p.pic_fields.bits;
    const bool lossless = !frame.quantizer && !frame.y_dc && !frame.uv_ac && !frame.uv_dc;
    if (p.profile != frame.profile || p.bit_depth != frame.depth ||
        p.frame_width != frame.width || p.frame_height != frame.height ||
        p.frame_header_length_in_bytes != frame.header_bytes || p.first_partition_size != frame.compressed_bytes ||
        p.filter_level != frame.filter_level || p.sharpness_level != frame.filter_sharpness ||
        p.log2_tile_columns != frame.tile_columns_log2 || p.log2_tile_rows != frame.tile_rows_log2 ||
        bool(f.frame_type) == frame.key || bool(f.show_frame) != frame.show_frame ||
        bool(f.error_resilient_mode) != frame.error_resilient ||
        (!frame.key && bool(f.intra_only) != frame.intra_only) ||
        bool(f.refresh_frame_context) != frame.refresh_context ||
        bool(f.frame_parallel_decoding_mode) != frame.frame_parallel ||
        bool(f.lossless_flag) != lossless || bool(f.segmentation_enabled) != frame.segmented)
        throw std::invalid_argument("VA VP9 picture parameters differ from the coded header");

    if (!frame.key && !frame.error_resilient && f.reset_frame_context != frame.reset_context)
        throw std::invalid_argument("VA VP9 entropy reset differs from the coded header");
    if (f.frame_context_idx != frame.context && !(frame.resets_past_state() && !f.frame_context_idx))
        throw std::invalid_argument("VA VP9 entropy context differs from the coded header");

    if (!frame.is_intra()) {
        const unsigned filter = frame.interpolation_filter ^ unsigned(frame.interpolation_filter <= 1);
        if (f.mcomp_filter_type != filter ||
            bool(f.allow_high_precision_mv) != frame.high_precision_mv ||
            std::array<unsigned, 3>{f.last_ref_frame, f.golden_ref_frame, f.alt_ref_frame} != frame.references)
            throw std::invalid_argument("VA VP9 active reference or motion settings differ from the coded header");
        if (!frame.error_resilient &&
            std::array<bool, 3>{bool(f.last_ref_frame_sign_bias), bool(f.golden_ref_frame_sign_bias),
                                bool(f.alt_ref_frame_sign_bias)} != frame.sign_bias)
            throw std::invalid_argument("VA VP9 reference signs differ from the coded header");
    }

    if (frame.segmented && (bool(f.segmentation_update_map) != frame.segment_map ||
                            (frame.segment_map && bool(f.segmentation_temporal_update) != frame.segment_temporal)))
        throw std::invalid_argument("VA VP9 segment-map flags differ from the coded header");
    if (frame.segment_map)
        for (unsigned i = 0; i < frame.segment_tree.size(); ++i)
            if (p.mb_segment_tree_probs[i] != frame.segment_tree[i])
                throw std::invalid_argument("VA VP9 segment tree differs from the coded header");
    if (frame.segment_temporal)
        for (unsigned i = 0; i < frame.segment_pred.size(); ++i)
            if (p.segment_pred_probs[i] != frame.segment_pred[i])
                throw std::invalid_argument("VA VP9 temporal segmentation differs from the coded header");
}
} // namespace tegra::va
