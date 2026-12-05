#include "va_h264_encode.hpp"

#include <algorithm>
#include <cstring>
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

bool invalid_ref(const VAPictureH264 &ref)
{
    return ref.picture_id == VA_INVALID_SURFACE || (ref.flags & VA_PICTURE_H264_INVALID);
}

}  // namespace

VAStatus H264EncodeInput::append(VABufferType type, unsigned element_size,
                                  const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAEncSequenceParameterBufferType:
        return copy_record(sequence, element_size, bytes);
    case VAEncPictureParameterBufferType:
        return copy_record(picture, element_size, bytes);
    case VAEncSliceParameterBufferType:
        return copy_record(slice, element_size, bytes);
    case VAEncMiscParameterBufferType: {
        VAEncMiscParameterType misc{};
        if (bytes.size() < sizeof(misc) || element_size != bytes.size())
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        std::memcpy(&misc, bytes.data(), sizeof(misc));
        // CQP encodes each picture independently of timing or bitrate.
        if (misc == VAEncMiscParameterTypeFrameRate &&
            bytes.size() == sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterFrameRate))
            return VA_STATUS_SUCCESS;
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

NvencIdrParameters H264EncodeInput::finish(const VAEncSequenceParameterBufferH264 &seq) const
{
    const auto layout = NvencH264::input_layout();
    if (seq.seq_parameter_set_id || seq.level_idc != 21 || seq.intra_period != 1 ||
        seq.intra_idr_period != 1 || seq.ip_period > 1 || seq.frame_cropping_flag ||
        seq.picture_width_in_mbs * 16U != layout.width ||
        seq.picture_height_in_mbs * 16U != layout.height ||
        seq.bit_depth_luma_minus8 || seq.bit_depth_chroma_minus8 || seq.max_num_ref_frames > 4 ||
        seq.seq_fields.bits.chroma_format_idc != 1 || !seq.seq_fields.bits.frame_mbs_only_flag ||
        seq.seq_fields.bits.mb_adaptive_frame_field_flag || seq.seq_fields.bits.seq_scaling_matrix_present_flag ||
        seq.seq_fields.bits.pic_order_cnt_type != 0)
        throw std::invalid_argument("unsupported H.264 Main IDR sequence");
    if (!picture || !slice)
        throw std::invalid_argument("incomplete H.264 encode picture");
    const auto &p = *picture;
    const auto &sl = *slice;
    if (p.frame_num || p.pic_parameter_set_id || p.seq_parameter_set_id ||
        !p.pic_fields.bits.idr_pic_flag || !p.pic_fields.bits.reference_pic_flag ||
        !p.pic_fields.bits.entropy_coding_mode_flag || !p.pic_fields.bits.deblocking_filter_control_present_flag ||
        p.pic_fields.bits.transform_8x8_mode_flag || p.pic_fields.bits.pic_order_present_flag ||
        p.pic_fields.bits.weighted_pred_flag || p.pic_fields.bits.weighted_bipred_idc ||
        p.pic_fields.bits.constrained_intra_pred_flag || p.pic_fields.bits.redundant_pic_cnt_present_flag ||
        p.pic_fields.bits.pic_scaling_matrix_present_flag ||
        p.chroma_qp_index_offset || p.second_chroma_qp_index_offset ||
        p.num_ref_idx_l1_active_minus1 ||
        !std::all_of(std::begin(p.ReferenceFrames), std::end(p.ReferenceFrames), invalid_ref))
        throw std::invalid_argument("unsupported H.264 encode picture fields");
    const int qp = static_cast<int>(p.pic_init_qp) + sl.slice_qp_delta;
    if (sl.slice_type != 2 || sl.pic_parameter_set_id || sl.macroblock_address ||
        sl.num_macroblocks != (layout.width / 16) * (layout.height / 16) ||
        sl.pic_order_cnt_lsb || sl.disable_deblocking_filter_idc ||
        sl.slice_alpha_c0_offset_div2 || sl.slice_beta_offset_div2 ||
        p.pic_init_qp > 51 || qp < 1 || qp > 51)
        throw std::invalid_argument("unsupported H.264 IDR slice fields");
    return {{layout.width, layout.height, seq.level_idc,
             4U + seq.seq_fields.bits.log2_max_frame_num_minus4,
             4U + seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4,
             seq.max_num_ref_frames, 1U + p.num_ref_idx_l0_active_minus1, p.pic_init_qp},
            static_cast<unsigned>(qp), sl.idr_pic_id};
}

}  // namespace tegra::va
