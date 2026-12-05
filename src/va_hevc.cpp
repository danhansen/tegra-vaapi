#include "va_hevc.hpp"
#include "hevc_slice.hpp"

#include <algorithm>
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

}  // namespace

VAStatus HevcInput::append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAPictureParameterBufferType:
        return read_record(parameters, element_size, bytes);
    case VASliceParameterBufferType:
        return read_record(slice, element_size, bytes);
    case VASliceDataBufferType:
        if (!slice || !stream.empty() || slice->slice_data_flag != VA_SLICE_DATA_FLAG_ALL ||
            !slice->slice_data_size || slice->slice_data_offset > bytes.size() ||
            slice->slice_data_size > bytes.size() - slice->slice_data_offset)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        stream = {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
        stream.insert(stream.end(), bytes.begin() + slice->slice_data_offset,
                      bytes.begin() + slice->slice_data_offset + slice->slice_data_size);
        return VA_STATUS_SUCCESS;
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

HevcDecodeData HevcInput::finish(VASurfaceID destination) const
{
    if (!parameters || !slice || stream.empty())
        throw std::invalid_argument("incomplete VA HEVC picture");
    const auto &p = *parameters;
    const auto &s = *slice;
    const auto &f = p.pic_fields.bits;
    const auto &h = p.slice_parsing_fields.bits;
    const auto nal = parse_hevc_slice(stream);
    constexpr unsigned unsupported_reference = VA_PICTURE_HEVC_INVALID | VA_PICTURE_HEVC_FIELD_PIC |
                                               VA_PICTURE_HEVC_BOTTOM_FIELD | VA_PICTURE_HEVC_LONG_TERM_REFERENCE;
    if (p.CurrPic.picture_id != destination || p.CurrPic.flags & unsupported_reference ||
        p.pic_width_in_luma_samples != 1280 || p.pic_height_in_luma_samples != 720 ||
        (p.bit_depth_luma_minus8 != 0 && p.bit_depth_luma_minus8 != 2) ||
        p.bit_depth_chroma_minus8 != p.bit_depth_luma_minus8 ||
        f.chroma_format_idc != 1 || f.separate_colour_plane_flag || f.pcm_enabled_flag ||
        f.scaling_list_enabled_flag || f.amp_enabled_flag || f.transform_skip_enabled_flag ||
        f.constrained_intra_pred_flag || f.weighted_bipred_flag || f.transquant_bypass_enabled_flag ||
        f.tiles_enabled_flag || f.pcm_loop_filter_disabled_flag ||
        h.long_term_ref_pics_present_flag || h.output_flag_present_flag ||
        h.cabac_init_present_flag || h.dependent_slice_segments_enabled_flag ||
        h.pps_slice_chroma_qp_offsets_present_flag || h.deblocking_filter_override_enabled_flag ||
        h.pps_disable_deblocking_filter_flag || h.slice_segment_header_extension_present_flag ||
        h.lists_modification_present_flag ||
        p.num_short_term_ref_pic_sets || p.num_long_term_ref_pic_sps ||
        p.num_extra_slice_header_bits || p.log2_max_pic_order_cnt_lsb_minus4 != 4 ||
        p.pps_cb_qp_offset || p.pps_cr_qp_offset || p.pps_beta_offset_div2 || p.pps_tc_offset_div2 ||
        !s.LongSliceFlags.fields.LastSliceOfPic || s.LongSliceFlags.fields.dependent_slice_segment_flag ||
        s.slice_segment_address || s.LongSliceFlags.fields.slice_type != static_cast<unsigned>(nal.type) ||
        (h.IdrPicFlag != 0) != nal.idr || (h.RapPicFlag != 0) != nal.idr)
        throw std::invalid_argument("VA picture is outside the qualified HEVC path");

    HevcDecodeData result;
    auto &seq = result.sequence;
    seq.depth = 8 + p.bit_depth_luma_minus8;
    seq.min_cb = 3 + p.log2_min_luma_coding_block_size_minus3;
    seq.max_cb = seq.min_cb + p.log2_diff_max_min_luma_coding_block_size;
    seq.min_tb = 2 + p.log2_min_transform_block_size_minus2;
    seq.max_tb = seq.min_tb + p.log2_diff_max_min_transform_block_size;
    seq.transform_depth_inter = p.max_transform_hierarchy_depth_inter;
    seq.transform_depth_intra = p.max_transform_hierarchy_depth_intra;
    seq.initial_qp = 26 + p.init_qp_minus26;
    seq.default_l0 = 1 + p.num_ref_idx_l0_default_active_minus1;
    seq.default_l1 = 1 + p.num_ref_idx_l1_default_active_minus1;
    seq.qp_delta_depth = p.diff_cu_qp_delta_depth;
    seq.parallel_merge_log2 = 2 + p.log2_parallel_merge_level_minus2;
    seq.sao = h.sample_adaptive_offset_enabled_flag;
    seq.temporal_mvp = h.sps_temporal_mvp_enabled_flag;
    seq.smooth_intra = f.strong_intra_smoothing_enabled_flag;
    seq.sign_data_hiding = f.sign_data_hiding_enabled_flag;
    seq.qp_delta = f.cu_qp_delta_enabled_flag;
    seq.weighted_pred = f.weighted_pred_flag;
    seq.entropy_sync = f.entropy_coding_sync_enabled_flag;
    seq.loop_filter_across_slices = f.pps_loop_filter_across_slices_enabled_flag;
    result.picture.idr = nal.idr;
    result.picture.reference = nal.reference;
    result.picture.poc = p.CurrPic.pic_order_cnt;
    for (const auto &ref : nal.short_term) {
        const auto poc = std::int64_t(result.picture.poc) + ref.delta_poc;
        const auto existing = std::find_if(std::begin(p.ReferenceFrames), std::end(p.ReferenceFrames),
            [&](const VAPictureHEVC &r) {
                return r.picture_id != VA_INVALID_SURFACE && !(r.flags & unsupported_reference) &&
                       r.pic_order_cnt == poc;
            });
        if (existing == std::end(p.ReferenceFrames))
            throw std::invalid_argument("HEVC RPS reference has no VA surface");
        result.references.push_back(existing->picture_id);
    }
    result.stream = stream;
    return result;
}

}  // namespace tegra::va
