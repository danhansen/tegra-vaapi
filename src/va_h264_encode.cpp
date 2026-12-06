#include "va_h264_encode.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace tegra::va {
namespace {

template<class T>
VAStatus copy_record(std::optional<T> &value, unsigned element_size,
                     const std::vector<std::byte> &bytes)
{
    if (value || element_size != sizeof(T) || bytes.size() != sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    T data;
    std::memcpy(&data, bytes.data(), sizeof(data));
    value = data;
    return VA_STATUS_SUCCESS;
}

template<class T>
VAStatus copy_misc(std::optional<T> &value, const std::vector<std::byte> &bytes)
{
    if (value || bytes.size() != sizeof(VAEncMiscParameterBuffer) + sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    T data{};
    std::memcpy(&data, bytes.data() + sizeof(VAEncMiscParameterBuffer), sizeof(T));
    value = data;
    return VA_STATUS_SUCCESS;
}

bool invalid_ref(const VAPictureH264 &ref)
{
    return ref.picture_id == VA_INVALID_SURFACE || (ref.flags & VA_PICTURE_H264_INVALID);
}

bool progressive_picture(const VAPictureH264 &picture, unsigned frame)
{
    constexpr auto forbidden = VA_PICTURE_H264_INVALID | VA_PICTURE_H264_TOP_FIELD |
                               VA_PICTURE_H264_BOTTOM_FIELD | VA_PICTURE_H264_NON_EXISTING |
                               VA_PICTURE_H264_LONG_TERM_REFERENCE;
    const auto order = static_cast<int>(2 * frame);
    return picture.picture_id != VA_INVALID_SURFACE && !(picture.flags & forbidden) &&
           picture.frame_idx == frame && picture.TopFieldOrderCnt == order &&
           picture.BottomFieldOrderCnt == order;
}

}  // namespace

VAStatus H264EncodeInput::append(VABufferType type, unsigned element_size,
                                  const std::vector<std::byte> &bytes, unsigned packed_modes, unsigned rc_mode)
{
    if (packed_parameter && type != VAEncPackedHeaderDataBufferType)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    switch (type) {
    case VAEncSequenceParameterBufferType:
        return copy_record(sequence, element_size, bytes);
    case VAEncPictureParameterBufferType:
        return copy_record(picture, element_size, bytes);
    case VAEncSliceParameterBufferType:
        return copy_record(slice, element_size, bytes);
    case VAEncPackedHeaderParameterBufferType: {
        if (!packed_modes)
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        if (copy_record(packed_parameter, element_size, bytes) == VA_STATUS_SUCCESS) {
            const auto &meta = *packed_parameter;
            const bool sequence = meta.type == VAEncPackedHeaderSequence &&
                                  (packed_modes & VA_ENC_PACKED_HEADER_SEQUENCE);
            const bool picture = meta.type == VAEncPackedHeaderPicture &&
                                 (packed_modes & VA_ENC_PACKED_HEADER_PICTURE);
            const bool raw = meta.type == VAEncPackedHeaderRawData &&
                             (packed_modes & (VA_ENC_PACKED_HEADER_RAW_DATA | VA_ENC_PACKED_HEADER_MISC));
            if ((sequence || picture || raw) && meta.has_emulation_bytes <= 1 && meta.bit_length &&
                meta.bit_length <= 8192 * 8 && meta.bit_length % 8 == 0)
                return VA_STATUS_SUCCESS;
        }
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    case VAEncPackedHeaderDataBufferType: {
        if (!packed_parameter || element_size != bytes.size() || bytes.size() != packed_parameter->bit_length / 8)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (packed_parameter->type == VAEncPackedHeaderRawData) {
            auto incoming = split_h264_packed_prefix(bytes, packed_parameter->has_emulation_bytes);
            if ((!incoming.aud.empty() && (!prefix.aud.empty() || !prefix.sei.empty())) ||
                prefix.sei.size() + incoming.sei.size() + prefix.aud.size() + incoming.aud.size() > 8192)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            if (!incoming.aud.empty())
                prefix.aud = std::move(incoming.aud);
            prefix.sei.insert(prefix.sei.end(), incoming.sei.begin(), incoming.sei.end());
            packed_parameter.reset();
            return VA_STATUS_SUCCESS;
        }
        auto incoming = split_h264_packed_headers(bytes, packed_parameter->has_emulation_bytes);
        const bool sequence = packed_parameter->type == VAEncPackedHeaderSequence;
        if ((sequence && incoming.sps.empty()) || (!sequence && !incoming.sps.empty()) ||
            (!incoming.sps.empty() && !packed.sps.empty()) || (!incoming.pps.empty() && !packed.pps.empty()))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (!incoming.sps.empty())
            packed.sps = std::move(incoming.sps);
        if (!incoming.pps.empty())
            packed.pps = std::move(incoming.pps);
        packed_parameter.reset();
        return VA_STATUS_SUCCESS;
    }
    case VAEncMiscParameterBufferType: {
        VAEncMiscParameterType misc{};
        if (bytes.size() < sizeof(misc) || element_size != bytes.size())
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        std::memcpy(&misc, bytes.data(), sizeof(misc));
        if (misc == VAEncMiscParameterTypeFrameRate) {
            std::optional<VAEncMiscParameterFrameRate> rate;
            if (frame_rate || copy_misc(rate, bytes) != VA_STATUS_SUCCESS ||
                !(rate->framerate & 0xffff) || rate->framerate_flags.value)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            frame_rate = rate->framerate;
            return VA_STATUS_SUCCESS;
        }
        if (rc_mode == VA_RC_CBR || rc_mode == VA_RC_VBR) {
            if (misc == VAEncMiscParameterTypeRateControl)
                return copy_misc(rate_control, bytes);
            if (misc == VAEncMiscParameterTypeHRD)
                return copy_misc(hrd, bytes);
        }
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

NvencIdrParameters H264EncodeInput::finish(const VAEncSequenceParameterBufferH264 &seq, VAProfile profile,
                                            unsigned coded_width, unsigned coded_height,
                                            std::optional<std::uint32_t> previous_rate, unsigned packed_modes,
                                            const H264PackedHeaders &previous_headers) const
{
    const bool lossless = profile == h264_high444_profile;
    const unsigned crop_unit = lossless ? 1 : 2;
    unsigned width = coded_width;
    unsigned height = coded_height;
    if (seq.frame_cropping_flag) {
        if (seq.frame_crop_left_offset || seq.frame_crop_top_offset ||
            seq.frame_crop_right_offset >= 16 / crop_unit || seq.frame_crop_bottom_offset >= 16 / crop_unit)
            throw std::invalid_argument("unsupported H.264 encode crop");
        width -= crop_unit * seq.frame_crop_right_offset;
        height -= crop_unit * seq.frame_crop_bottom_offset;
    }
    const auto layout = NvencH264::input_layout(width, height);
    const bool ip = seq.intra_period > 1;
    const bool high = profile == VAProfileH264High;
    const bool baseline = profile == VAProfileH264ConstrainedBaseline;
    if (seq.seq_parameter_set_id || !seq.intra_period ||
        seq.intra_period > NvencH264::max_ip_frames || seq.intra_idr_period != seq.intra_period ||
        seq.ip_period > 1 || (ip && (seq.ip_period != 1 || seq.max_num_ref_frames != 1 ||
                                    seq.seq_fields.bits.log2_max_frame_num_minus4 != 4 ||
                                    (seq.seq_fields.bits.pic_order_cnt_type == 0 &&
                                     seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 != 4))) ||
        seq.picture_width_in_mbs * 16U != coded_width ||
        seq.picture_height_in_mbs * 16U != coded_height ||
        seq.bit_depth_luma_minus8 || seq.bit_depth_chroma_minus8 || seq.max_num_ref_frames > 4 ||
        seq.seq_fields.bits.chroma_format_idc != (lossless ? 3U : 1U) || !seq.seq_fields.bits.frame_mbs_only_flag ||
        seq.seq_fields.bits.mb_adaptive_frame_field_flag || seq.seq_fields.bits.seq_scaling_matrix_present_flag ||
        (seq.seq_fields.bits.pic_order_cnt_type != 0 && seq.seq_fields.bits.pic_order_cnt_type != 2))
        throw std::invalid_argument("unsupported H.264 encode sequence");
    if (!picture || !slice)
        throw std::invalid_argument("incomplete H.264 encode picture");
    const auto &p = *picture;
    const auto &sl = *slice;
    const bool idr = p.pic_fields.bits.idr_pic_flag != 0;
    if (p.pic_parameter_set_id || p.seq_parameter_set_id || !p.pic_fields.bits.reference_pic_flag ||
        (idr ? p.frame_num != 0 : !ip || !p.frame_num || p.frame_num >= seq.intra_period) ||
        !progressive_picture(p.CurrPic, p.frame_num) ||
        (bool(p.pic_fields.bits.entropy_coding_mode_flag) != !(baseline || lossless)) ||
        ((!high && !lossless) && p.pic_fields.bits.transform_8x8_mode_flag) ||
        (lossless && !p.pic_fields.bits.transform_8x8_mode_flag) || p.pic_fields.bits.pic_order_present_flag ||
        p.pic_fields.bits.weighted_pred_flag || p.pic_fields.bits.weighted_bipred_idc ||
        p.pic_fields.bits.constrained_intra_pred_flag || p.pic_fields.bits.redundant_pic_cnt_present_flag ||
        p.pic_fields.bits.pic_scaling_matrix_present_flag ||
        p.chroma_qp_index_offset || p.second_chroma_qp_index_offset ||
        p.num_ref_idx_l1_active_minus1 || (ip && p.num_ref_idx_l0_active_minus1) ||
        !std::all_of(std::begin(p.ReferenceFrames) + (idr ? 0 : 1),
                     std::end(p.ReferenceFrames), invalid_ref) ||
        (!idr && !progressive_picture(p.ReferenceFrames[0], p.frame_num - 1)))
        throw std::invalid_argument("unsupported H.264 encode picture fields");
    const int qp = static_cast<int>(p.pic_init_qp) + sl.slice_qp_delta;
    if ((idr ? sl.slice_type != 2 && sl.slice_type != 7 : sl.slice_type != 0 && sl.slice_type != 5) ||
        sl.macroblock_info != VA_INVALID_ID ||
        sl.pic_parameter_set_id || sl.macroblock_address ||
        sl.num_macroblocks != (coded_width / 16) * (coded_height / 16) ||
        (seq.seq_fields.bits.pic_order_cnt_type == 0 && sl.pic_order_cnt_lsb != 2U * p.frame_num) ||
        (!idr && (sl.RefPicList0[0].picture_id != p.ReferenceFrames[0].picture_id ||
                  !progressive_picture(sl.RefPicList0[0], p.frame_num - 1) ||
                  sl.num_ref_idx_l0_active_minus1 ||
                  !std::all_of(std::begin(sl.RefPicList0) + 1, std::end(sl.RefPicList0), invalid_ref) ||
                  !std::all_of(std::begin(sl.RefPicList1), std::end(sl.RefPicList1), invalid_ref))) ||
        sl.disable_deblocking_filter_idc || sl.cabac_init_idc ||
        sl.slice_alpha_c0_offset_div2 || sl.slice_beta_offset_div2 ||
        p.pic_init_qp > 51 || (lossless ? qp != 0 : qp < 1 || qp > 51))
        throw std::invalid_argument("unsupported H.264 encode slice fields");
    NvencIdrParameters parameters{
        {layout.width, layout.height, seq.level_idc,
         4U + seq.seq_fields.bits.log2_max_frame_num_minus4,
         4U + seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4,
         seq.max_num_ref_frames, 1U + p.num_ref_idx_l0_active_minus1, p.pic_init_qp,
         seq.seq_fields.bits.pic_order_cnt_type,
         p.pic_fields.bits.deblocking_filter_control_present_flag != 0},
        // Preserve valid IDs. The driver owns slice headers and can correct
        // a repeated ID when a client submits one on successive IDRs.
        static_cast<unsigned>(qp), sl.idr_pic_id, true,
    };
    if (seq.vui_parameters_present_flag) {
        const auto flags = seq.vui_fields.bits;
        parameters.headers.vui = H264Vui{
            flags.aspect_ratio_info_present_flag != 0, flags.timing_info_present_flag != 0,
            flags.bitstream_restriction_flag != 0, flags.fixed_frame_rate_flag != 0,
            flags.motion_vectors_over_pic_boundaries_flag != 0,
            seq.aspect_ratio_idc, seq.sar_width, seq.sar_height, seq.num_units_in_tick, seq.time_scale,
            flags.log2_max_mv_length_horizontal, flags.log2_max_mv_length_vertical,
        };
    }
    const auto rate = frame_rate ? frame_rate : previous_rate;
    if (rate) {
        const unsigned numerator = *rate & 0xffff;
        const unsigned denominator = std::max(1U, *rate >> 16);
        if (!parameters.headers.vui)
            parameters.headers.vui.emplace();
        auto &vui = *parameters.headers.vui;
        if (vui.timing) {
            if (std::uint64_t(vui.scale) * denominator != 2ULL * numerator * vui.tick)
                throw std::invalid_argument("VA frame rate disagrees with H.264 timing");
        } else {
            vui.timing = true;
            vui.tick = denominator;
            vui.scale = 2 * numerator;
        }
    }
    parameters.headers.profile_idc = lossless ? 244 : baseline ? 66 : high ? 100 : 77;
    parameters.headers.transform8x8 = p.pic_fields.bits.transform_8x8_mode_flag;
    validate_h264_headers(parameters.headers);
    if (packed_parameter || ((packed_modes & VA_ENC_PACKED_HEADER_SEQUENCE) && sequence && packed.sps.empty()))
        throw std::invalid_argument("missing packed H.264 sequence data");
    parameters.emit_packed_sps = !packed.sps.empty();
    parameters.emit_packed_pps = !packed.pps.empty();
    parameters.packed.sps = packed.sps.empty() ? previous_headers.sps : packed.sps;
    parameters.packed.pps = packed.pps.empty() ? previous_headers.pps : packed.pps;
    if ((packed_modes & VA_ENC_PACKED_HEADER_PICTURE) && parameters.packed.pps.empty())
        throw std::invalid_argument("missing packed H.264 picture data");
    parameters.prefix = prefix;
    return parameters;
}

NvencH264RateControl h264_rate_control(unsigned rc_mode, const VAEncSequenceParameterBufferH264 &sequence,
                                      const H264Headers &headers, const VAEncMiscParameterRateControl &rate,
                                      const std::optional<VAEncMiscParameterHRD> &hrd)
{
    const bool cbr = rc_mode == VA_RC_CBR;
    // FFmpeg explicitly disables per-macroblock control. The native modes
    // adjust QP per row. The quality factors apply to other VA modes.
    constexpr unsigned supported_flags = 1U | (2U << 3);
    if ((!cbr && (!rate.target_percentage || rate.target_percentage > 100)) || rate.basic_unit_size ||
        (rate.rc_flags.value & ~supported_flags) || rate.target_frame_size)
        throw std::invalid_argument("unsupported VA H.264 rate-control parameters");
    const auto target = cbr ? rate.bits_per_second :
        static_cast<unsigned>(std::uint64_t(rate.bits_per_second) * rate.target_percentage / 100);
    const auto window = std::uint64_t(target) * rate.window_size / 1000;
    const auto buffer = hrd && hrd->buffer_size ? hrd->buffer_size :
        (window ? window : 2ULL * rate.bits_per_second);
    const auto &vui = headers.vui;
    const auto fps_256 = vui && vui->timing ? std::uint64_t(vui->scale) * 128 / vui->tick : 24U * 256;
    if (buffer > std::numeric_limits<unsigned>::max() || fps_256 > std::numeric_limits<unsigned>::max())
        throw std::invalid_argument("VA H.264 rate-control parameters overflow the firmware record");
    NvencH264RateControl control{
        cbr ? NvencH264RateMode::cbr : NvencH264RateMode::vbr,
        target, rate.bits_per_second, static_cast<unsigned>(buffer), static_cast<unsigned>(fps_256),
        sequence.intra_period, hrd && hrd->buffer_size ? std::optional<unsigned>{hrd->initial_buffer_fullness}
                                                       : std::nullopt,
        rate.initial_qp, rate.min_qp, rate.max_qp,
    };
    control.validate(NvencH264::max_ip_frames);
    return control;
}

}  // namespace tegra::va
