#include "va_hevc_encode.hpp"
#include "va_rate_control.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace tegra::va {
namespace {
template<class T>
VAStatus copy_record(std::optional<T> &record, unsigned size, const std::vector<std::byte> &bytes)
{
    if (record || size != sizeof(T) || bytes.size() != sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    record.emplace();
    std::memcpy(&*record, bytes.data(), sizeof(T));
    return VA_STATUS_SUCCESS;
}

template<class T>
VAStatus copy_misc(std::optional<T> &record, const std::vector<std::byte> &bytes)
{
    constexpr auto offset = sizeof(VAEncMiscParameterBuffer);
    if (record || bytes.size() != offset + sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    record.emplace();
    std::memcpy(&*record, bytes.data() + offset, sizeof(T));
    return VA_STATUS_SUCCESS;
}

bool invalid_ref(const VAPictureHEVC &ref)
{
    return ref.picture_id == VA_INVALID_SURFACE || (ref.flags & VA_PICTURE_HEVC_INVALID);
}

// Legacy VAEncPackedHeaderHEVC_SEI is deprecated in favour of RawData.
constexpr unsigned legacy_hevc_sei = 0x80000001U;

constexpr unsigned forbidden_picture = VA_PICTURE_HEVC_INVALID | VA_PICTURE_HEVC_FIELD_PIC |
                                       VA_PICTURE_HEVC_BOTTOM_FIELD | VA_PICTURE_HEVC_LONG_TERM_REFERENCE;
}  // namespace

VAStatus HevcEncodeInput::append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes,
                                 unsigned packed_modes)
{
    if (packed_parameter && type != VAEncPackedHeaderDataBufferType)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    switch (type) {
    case VAEncSequenceParameterBufferType: return copy_record(sequence, size, bytes);
    case VAEncPictureParameterBufferType: return copy_record(picture, size, bytes);
    case VAEncSliceParameterBufferType: return copy_record(slice, size, bytes);
    case VAEncPackedHeaderParameterBufferType: {
        if (!packed_modes)
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        if (copy_record(packed_parameter, size, bytes) != VA_STATUS_SUCCESS)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        const auto &meta = *packed_parameter;
        const bool legacy = meta.type == legacy_hevc_sei && (packed_modes & VA_ENC_PACKED_HEADER_MISC);
        const bool raw = meta.type == VAEncPackedHeaderRawData &&
            (packed_modes & (VA_ENC_PACKED_HEADER_MISC | VA_ENC_PACKED_HEADER_RAW_DATA));
        const bool sequence = meta.type == VAEncPackedHeaderSequence && (packed_modes & VA_ENC_PACKED_HEADER_SEQUENCE);
        if ((!raw && !legacy && !sequence) || (sequence && meta.has_emulation_bytes != 1) ||
            meta.has_emulation_bytes > 1 ||
            !meta.bit_length || meta.bit_length % 8 || meta.bit_length / 8 > hevc_max_packed_prefix_bytes)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        return VA_STATUS_SUCCESS;
    }
    case VAEncPackedHeaderDataBufferType: {
        if (!packed_parameter || size != bytes.size() || bytes.size() != packed_parameter->bit_length / 8)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (packed_parameter->type == VAEncPackedHeaderSequence) {
            if (client_headers)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            client_headers = std::make_shared<HevcCqpClientHeaders>(parse_hevc_cqp_client_headers(bytes, &prefix));
            packed_parameter.reset();
            return VA_STATUS_SUCCESS;
        }
        auto incoming = HevcPackedPrefix::parse(bytes, packed_parameter->has_emulation_bytes);
        if (packed_parameter->type == legacy_hevc_sei && !incoming.aud().empty())
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        prefix.append(std::move(incoming));
        packed_parameter.reset();
        return VA_STATUS_SUCCESS;
    }
    case VAEncMiscParameterBufferType: {
        VAEncMiscParameterType misc{};
        if (bytes.size() < sizeof(misc) || size != bytes.size())
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        std::memcpy(&misc, bytes.data(), sizeof(misc));
        if (misc == VAEncMiscParameterTypeRateControl)
            return copy_misc(rate_control, bytes);
        if (misc == VAEncMiscParameterTypeHRD)
            return copy_misc(hrd, bytes);
        if (misc != VAEncMiscParameterTypeFrameRate)
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        VAEncMiscParameterFrameRate rate{};
        if (frame_rate || bytes.size() != sizeof(VAEncMiscParameterBuffer) + sizeof(rate))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        std::memcpy(&rate, bytes.data() + sizeof(VAEncMiscParameterBuffer), sizeof(rate));
        if (!(rate.framerate & 0xffff) || rate.framerate_flags.value)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        frame_rate = rate.framerate;
        return VA_STATUS_SUCCESS;
    }
    default: return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

HevcEncodeParameters HevcEncodeInput::finish(const VAEncSequenceParameterBufferHEVC &seq,
                                           NvencHevcFormat format, unsigned width, unsigned height, unsigned previous_rate) const
{
    if (!picture || !slice || packed_parameter)
        throw std::invalid_argument("incomplete HEVC encode picture");
    const auto &p = *picture;
    const auto &s = *slice;
    const auto &fields = seq.seq_fields.bits;
    const auto *full = std::get_if<Pixel444>(&format);
    const auto depth = full ? (sample_bytes(*full) - 1) * 2 :
        format == NvencHevcFormat{Pixel420::p010} ? 2U : 0U;
    const bool idr = p.pic_fields.bits.idr_pic_flag;
    const bool b = s.slice_type == 0;
    if (!prefix.permits_picture_type(b ? 2U : idr ? 0U : 1U))
        throw std::invalid_argument("packed HEVC AUD disagrees with the picture type");
    const bool reordered = seq.ip_period > 1;
    const bool cu16 = seq.log2_min_luma_coding_block_size_minus3 == 1;
    const bool fixed_rps = cu16 && !p.pic_fields.bits.cu_qp_delta_enabled_flag;
    const bool lossless = p.pic_fields.bits.transquant_bypass_enabled_flag;
    if (lossless && (!fixed_rps || !full || (depth && depth != 2)))
        throw std::invalid_argument("HEVC lossless requires no-delta 4:4:4 CQP");
    if (cu16 && ((full && !fixed_rps) || reordered || s.slice_fields.bits.slice_deblocking_filter_disabled_flag ||
                 (!fixed_rps && !s.slice_fields.bits.slice_loop_filter_across_slices_enabled_flag) ||
                 !p.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag ||
                 (!fixed_rps && p.diff_cu_qp_delta_depth) ||
                 (fixed_rps && (p.num_ref_idx_l0_default_active_minus1 || p.num_ref_idx_l1_default_active_minus1)) ||
                 s.slice_beta_offset_div2 || s.slice_tc_offset_div2))
        throw std::invalid_argument("unsupported deblocking or picture tools for 16x16 minimum HEVC CU");
    const auto poc = p.decoded_curr_pic.pic_order_cnt;
    const int qp = static_cast<int>(p.pic_init_qp) + s.slice_qp_delta;
    const auto blocks = [](unsigned size) { return (size + 31) / 32; };
    if (!NvencHevc::valid_extent(width, height) || seq.general_profile_idc != (full ? 4U : depth ? 2U : 1U) ||
        !NvencHevc::valid_level(seq.general_level_idc, width, height, frame_rate.value_or(previous_rate)) ||
        seq.general_tier_flag ||
        seq.pic_width_in_luma_samples < width || seq.pic_height_in_luma_samples < height ||
        blocks(seq.pic_width_in_luma_samples) != blocks(width) ||
        blocks(seq.pic_height_in_luma_samples) != blocks(height) ||
        fields.chroma_format_idc != (full ? 3U : 1U) || fields.separate_colour_plane_flag ||
        fields.bit_depth_luma_minus8 != depth || fields.bit_depth_chroma_minus8 != depth ||
        !fields.amp_enabled_flag || !fields.sample_adaptive_offset_enabled_flag ||
        fields.scaling_list_enabled_flag || fields.pcm_enabled_flag || fields.sps_temporal_mvp_enabled_flag ||
        seq.log2_min_luma_coding_block_size_minus3 > 1 ||
        seq.log2_diff_max_min_luma_coding_block_size != (cu16 ? 1U : 2U) ||
        seq.log2_min_transform_block_size_minus2 || seq.log2_diff_max_min_transform_block_size != 3 ||
        seq.max_transform_hierarchy_depth_inter != 3 || seq.max_transform_hierarchy_depth_intra != 3 ||
        !seq.intra_period || seq.intra_period > 256 || seq.intra_idr_period != seq.intra_period ||
        seq.ip_period > 3)
        throw std::invalid_argument("unsupported HEVC encode sequence");
    if (poc < 0 || static_cast<unsigned>(poc) >= seq.intra_period || ((poc == 0) != idr) ||
        (b && (!reordered || idr)) || bool(p.pic_fields.bits.reference_pic_flag) == b ||
        p.decoded_curr_pic.flags & forbidden_picture || p.pic_fields.bits.coding_type != (idr ? 1U : b ? 3U : 2U) ||
        p.nal_unit_type != (idr ? 19U : b ? 0U : 1U) || p.slice_pic_parameter_set_id ||
        !p.pic_fields.bits.transform_skip_enabled_flag ||
        p.pic_fields.bits.tiles_enabled_flag || p.pic_fields.bits.entropy_coding_sync_enabled_flag ||
        p.pic_fields.bits.weighted_pred_flag || p.pic_fields.bits.weighted_bipred_flag ||
        p.pic_fields.bits.scaling_list_data_present_flag ||
        p.pps_cb_qp_offset || p.pps_cr_qp_offset ||
        !std::all_of(std::begin(p.reference_frames) + (idr ? 0 : b ? 2 : 1),
                     std::end(p.reference_frames), invalid_ref))
        throw std::invalid_argument("unsupported HEVC encode picture fields");
    const bool invalid_qp = lossless ? qp != -6 * static_cast<int>(depth) : qp < 0 || qp > 51;
    if (s.slice_type != (idr ? 2U : b ? 0U : 1U) || s.slice_segment_address ||
        s.num_ctu_in_slice != blocks(width) * blocks(height) || s.slice_pic_parameter_set_id ||
        !s.slice_fields.bits.last_slice_of_pic_flag || s.slice_fields.bits.dependent_slice_segment_flag ||
        !s.slice_fields.bits.slice_sao_luma_flag || !s.slice_fields.bits.slice_sao_chroma_flag ||
        s.slice_fields.bits.slice_temporal_mvp_enabled_flag || s.slice_fields.bits.cabac_init_flag ||
        s.slice_cb_qp_offset || s.slice_cr_qp_offset || invalid_qp)
        throw std::invalid_argument("unsupported HEVC encode slice");
    if (!idr) {
        const auto &past = p.reference_frames[0];
        const auto &future = p.reference_frames[1];
        const auto matches = [&](const VAPictureHEVC &ref, const VAPictureHEVC &entry) {
            return !invalid_ref(ref) && !invalid_ref(entry) &&
                !((ref.flags | entry.flags) & forbidden_picture) &&
                ref.picture_id == entry.picture_id && ref.pic_order_cnt == entry.pic_order_cnt;
        };
        if (!matches(past, s.ref_pic_list0[0]) || past.pic_order_cnt < 0 || past.pic_order_cnt >= poc ||
            (!reordered && past.pic_order_cnt != poc - 1) ||
            (b && (!matches(future, s.ref_pic_list1[0]) || future.picture_id == past.picture_id ||
                   future.pic_order_cnt <= poc || unsigned(future.pic_order_cnt) >= seq.intra_period)) ||
            s.num_ref_idx_l0_active_minus1 || s.num_ref_idx_l1_active_minus1 ||
            !std::all_of(std::begin(s.ref_pic_list0) + 1, std::end(s.ref_pic_list0), invalid_ref) ||
            !std::all_of(std::begin(s.ref_pic_list1) + unsigned(b), std::end(s.ref_pic_list1), invalid_ref))
            throw std::invalid_argument("unsupported HEVC reference picture lists");
    }
    HevcEncodeParameters result{width, height, seq.general_level_idc, qp, unsigned(poc)};
    result.vui = hevc_encode_vui(seq);
    result.prefix = prefix;
    if (lossless)
        result.coding = NvencHevcCoding::lossless444;
    else if (cu16)
        result.coding = fixed_rps ? NvencHevcCoding::cu16_cqp : NvencHevcCoding::cu16_vbr;
    result.intra_period = seq.intra_period;
    if (reordered)
        result.order = NvencHevcOrder{result.poc, seq.ip_period};
    return result;
}

std::optional<NvencHevcVui> hevc_encode_vui(const VAEncSequenceParameterBufferHEVC &seq)
{
    if (!seq.vui_parameters_present_flag)
        return std::nullopt;
    const auto &fields = seq.vui_fields.bits;
    if (seq.vui_parameters_present_flag != 1 || fields.field_seq_flag)
        throw std::invalid_argument("unsupported HEVC VUI fields");
    if (fields.bitstream_restriction_flag &&
        (fields.tiles_fixed_structure_flag || !fields.motion_vectors_over_pic_boundaries_flag ||
         !fields.restricted_ref_pic_lists_flag || seq.min_spatial_segmentation_idc ||
         seq.max_bytes_per_pic_denom || seq.max_bits_per_min_cu_denom ||
         fields.log2_max_mv_length_horizontal != 15 || fields.log2_max_mv_length_vertical != 15))
        throw std::invalid_argument("unsupported HEVC VUI bitstream restrictions");
    NvencHevcVui vui{};
    vui.bitstream_restriction = fields.bitstream_restriction_flag;
    vui.neutral_chroma = fields.neutral_chroma_indication_flag;
    if (fields.aspect_ratio_info_present_flag) {
        vui.aspect_idc = seq.aspect_ratio_idc;
        if (seq.aspect_ratio_idc == 255) {
            vui.sar_width = seq.sar_width;
            vui.sar_height = seq.sar_height;
        }
    }
    if (fields.vui_timing_info_present_flag) {
        if (!seq.vui_num_units_in_tick && !seq.vui_time_scale)
            throw std::invalid_argument("invalid HEVC VUI timing");
        vui.units_in_tick = seq.vui_num_units_in_tick;
        vui.time_scale = seq.vui_time_scale;
    }
    vui.validate();
    return vui;
}

NvencRateControl hevc_rate_control(unsigned mode, const VAEncSequenceParameterBufferHEVC &sequence,
                                  unsigned frame_rate, const VAEncMiscParameterRateControl &rate,
                                  const std::optional<VAEncMiscParameterHRD> &hrd)
{
    const auto fps_256 = frame_rate ? (frame_rate & 0xffffU) * 256U / std::max(1U, frame_rate >> 16) : 24U * 256;
    return va_rate_control(mode, sequence.intra_period, 256, fps_256, rate, hrd);
}

}  // namespace tegra::va
