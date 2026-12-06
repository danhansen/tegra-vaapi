#include "va_h264.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace tegra::va {
namespace {

SlicePiece piece(unsigned flags)
{
    switch (flags) {
    case VA_SLICE_DATA_FLAG_ALL: return SlicePiece::complete;
    case VA_SLICE_DATA_FLAG_BEGIN: return SlicePiece::begin;
    case VA_SLICE_DATA_FLAG_MIDDLE: return SlicePiece::continuation;
    case VA_SLICE_DATA_FLAG_END: return SlicePiece::end;
    default: throw std::invalid_argument("invalid VA H.264 slice fragment flag");
    }
}

template<class T>
T read(const std::byte *bytes)
{
    T out{};
    std::memcpy(&out, bytes, sizeof(out));
    return out;
}

}  // namespace

VAStatus H264Input::append(VABufferType type, unsigned element_size,
                           const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAPictureParameterBufferType:
        if (parameters_ || bytes.size() != sizeof(VAPictureParameterBufferH264) ||
            element_size != sizeof(VAPictureParameterBufferH264))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        parameters_ = read<VAPictureParameterBufferH264>(bytes.data());
        return VA_STATUS_SUCCESS;
    case VAIQMatrixBufferType:
        if (weights_ || bytes.size() != sizeof(VAIQMatrixBufferH264) ||
            element_size != sizeof(VAIQMatrixBufferH264))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        weights_ = read<VAIQMatrixBufferH264>(bytes.data());
        return VA_STATUS_SUCCESS;
    case VASliceParameterBufferType:
        if (!parameters_ || element_size != sizeof(VASliceParameterBufferH264) ||
            bytes.empty() || bytes.size() % element_size ||
            bytes.size() / element_size > 255 - slices_.size())
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        for (std::size_t offset = 0; offset < bytes.size(); offset += element_size)
            slices_.push_back(read<VASliceParameterBufferH264>(bytes.data() + offset));
        return VA_STATUS_SUCCESS;
    case VASliceDataBufferType:
        if (slices_.empty())
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        for (const auto &slice : slices_) {
            if (!slice.slice_data_size || slice.slice_data_offset >= bytes.size() ||
                slice.slice_data_size > bytes.size() - slice.slice_data_offset)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            if (slice.slice_type != 0 && slice.slice_type != 2 &&
                !(slice.slice_type == 1 && profile_ != VAProfileH264ConstrainedBaseline))
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            const auto fragment = piece(slice.slice_data_flag);
            if (fragment == SlicePiece::begin || fragment == SlicePiece::complete) {
                const auto *data = bytes.data() + slice.slice_data_offset;
                const auto nal = std::to_integer<unsigned>(*data) & 31;
                unsigned view = 0;
                if (nal == 20 && profile_ == VAProfileH264StereoHigh) {
                    const auto mvc = h264_mvc_view(data, slice.slice_data_size);
                    if (!mvc)
                        return VA_STATUS_ERROR_INVALID_PARAMETER;
                    view = *mvc;
                } else if (nal != 1 && nal != 5) {
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
                if (idr_ && (*idr_ != (nal == 5) || mvc_view_ != view))
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                idr_ = nal == 5;
                mvc_view_ = view;
                if (view && slice.slice_type != 2) {
                    const auto add_refs = [](auto &list, const auto &refs, unsigned count) {
                        if (count > std::size(refs))
                            return false;
                        for (unsigned index = 0; index < count; ++index) {
                            const auto &ref = refs[index];
                            if (ref.picture_id == VA_INVALID_SURFACE || ref.flags & VA_PICTURE_H264_INVALID)
                                break;
                            if (std::find(list.begin(), list.end(), ref.picture_id) == list.end())
                                list.push_back(ref.picture_id);
                        }
                        return true;
                    };
                    if (!add_refs(mvc_slice_lists_[0], slice.RefPicList0, 1U + slice.num_ref_idx_l0_active_minus1) ||
                        (slice.slice_type == 1 &&
                         !add_refs(mvc_slice_lists_[1], slice.RefPicList1, 1U + slice.num_ref_idx_l1_active_minus1)))
                        return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
                if (!first_slice_)
                    first_slice_ = slice;
            }
            stream_.append(fragment, bytes.data(), bytes.size(), slice.slice_data_offset,
                           slice.slice_data_size);
        }
        slices_.clear();
        return VA_STATUS_SUCCESS;
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

unsigned h264_fields(unsigned flags)
{
    return (flags & VA_PICTURE_H264_TOP_FIELD ? 1U : 0U) |
           (flags & VA_PICTURE_H264_BOTTOM_FIELD ? 2U : 0U);
}

std::vector<VAPictureH264> H264Input::references() const
{
    if (!parameters_)
        throw std::invalid_argument("missing H.264 picture parameters");
    std::vector<VAPictureH264> result;
    for (const auto &ref : parameters_->ReferenceFrames) {
        if (ref.picture_id == VA_INVALID_SURFACE || ref.flags & VA_PICTURE_H264_INVALID)
            continue;
        if (ref.flags & VA_PICTURE_H264_NON_EXISTING || ref.frame_idx > UINT16_MAX)
            throw std::invalid_argument("unsupported H.264 reference picture");
        result.push_back(ref);
    }
    return result;
}

H264DecodeData H264Input::finish(VASurfaceID target, Nv12Layout layout) const
{
    if (!parameters_ || !first_slice_ || !idr_ || !slices_.empty())
        throw std::invalid_argument("incomplete H.264 picture");
    const auto &p = *parameters_;
    const auto &first = *first_slice_;
    const auto &sequence = p.seq_fields.bits;
    const bool mvc = profile_ == VAProfileH264StereoHigh;
    const auto field = h264_fields(p.CurrPic.flags);
    if (p.CurrPic.picture_id != target ||
        !h264_extent(layout.width, layout.height, sequence.frame_mbs_only_flag && !mvc) ||
        p.picture_width_in_mbs_minus1 + 1U != h264_macroblocks(layout.width) ||
        p.picture_height_in_mbs_minus1 + 1U != h264_frame_rows(layout.height, sequence.frame_mbs_only_flag) ||
        p.bit_depth_luma_minus8 ||
        p.bit_depth_chroma_minus8 || p.seq_fields.bits.chroma_format_idc != 1 ||
        (sequence.frame_mbs_only_flag && sequence.mb_adaptive_frame_field_flag) ||
        p.seq_fields.bits.residual_colour_transform_flag ||
        (p.pic_fields.bits.field_pic_flag ? (field != 1 && field != 2) : field == 1 || field == 2) ||
        (p.pic_fields.bits.entropy_coding_mode_flag && profile_ == VAProfileH264ConstrainedBaseline) ||
        (p.pic_fields.bits.transform_8x8_mode_flag && profile_ != VAProfileH264High && !mvc) ||
        p.seq_fields.bits.pic_order_cnt_type == 1 ||
        (p.CurrPic.flags & (VA_PICTURE_H264_INVALID | VA_PICTURE_H264_NON_EXISTING)) ||
        (mvc && !sequence.frame_mbs_only_flag) || p.num_ref_frames > 16)
        throw std::invalid_argument("picture is outside the supported 8-bit H.264 frame path");

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    if (p.num_slice_groups_minus1)
        throw std::invalid_argument("H.264 flexible macroblock ordering is unsupported");
#pragma GCC diagnostic pop
    H264DecodeData data;
    data.max_references = mvc ? std::min(2U * p.num_ref_frames + 1, H264Slots::reference_count)
                            : p.num_ref_frames;
    if (mvc) {
        data.picture.mvc.emplace();
        data.picture.mvc->view_id = mvc_view_;
        data.mvc_slice_lists = mvc_slice_lists_;
    }
    data.picture.idr = *idr_;
    data.picture.reference = p.pic_fields.bits.reference_pic_flag;
    data.picture.frame_number = p.frame_num;
    if (p.pic_fields.bits.field_pic_flag) {
        data.picture.field = field;
        data.field_surface = target;
    }
    data.picture.top_order = p.CurrPic.TopFieldOrderCnt;
    data.picture.bottom_order = p.CurrPic.BottomFieldOrderCnt;
    auto &c = data.picture.controls;
    c.log2_frame_number_minus4 = p.seq_fields.bits.log2_max_frame_num_minus4;
    c.poc_type = p.seq_fields.bits.pic_order_cnt_type;
    c.log2_poc_minus4 = c.poc_type == 0 ? p.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 : 0;
    c.ref_l0_minus1 = first.num_ref_idx_l0_active_minus1;
    c.ref_l1_minus1 = first.num_ref_idx_l1_active_minus1;
    c.initial_qp_minus26 = p.pic_init_qp_minus26;
    c.chroma_qp_offset = p.chroma_qp_index_offset;
    c.second_chroma_qp_offset = p.second_chroma_qp_index_offset;
    c.cabac = p.pic_fields.bits.entropy_coding_mode_flag;
    c.transform8x8 = p.pic_fields.bits.transform_8x8_mode_flag;
    c.bottom_field_order_in_frame = p.pic_fields.bits.pic_order_present_flag;
    c.deblock_control = p.pic_fields.bits.deblocking_filter_control_present_flag;
    c.redundant_pic_count = p.pic_fields.bits.redundant_pic_cnt_present_flag;
    c.constrained_intra = p.pic_fields.bits.constrained_intra_pred_flag;
    c.direct8x8 = sequence.direct_8x8_inference_flag;
    c.frame_mbs_only = sequence.frame_mbs_only_flag;
    c.mbaff = sequence.mb_adaptive_frame_field_flag && !data.picture.field;
    c.weighted_pred = p.pic_fields.bits.weighted_pred_flag;
    c.weighted_bipred = p.pic_fields.bits.weighted_bipred_idc;
    if (weights_) {
        constexpr auto size_4x4 = sizeof(weights_->ScalingList4x4);
        std::memcpy(data.picture.scaling.data(), weights_->ScalingList4x4, size_4x4);
        std::memcpy(data.picture.scaling.data() + size_4x4, weights_->ScalingList8x8,
                    sizeof(weights_->ScalingList8x8));
    }
    data.references = references();
    if (mvc)
        for (const auto &list : data.mvc_slice_lists)
            for (const auto id : list)
                if (std::none_of(data.references.begin(), data.references.end(),
                    [&](const auto &ref) { return ref.picture_id == id; }))
                    throw std::invalid_argument("VA MVC slice reference is missing from the DPB");
    if (data.references.size() > p.num_ref_frames + (data.picture.field || mvc_view_ ? 1U : 0U))
        throw std::invalid_argument("too many H.264 picture references");
    data.stream = stream_.finish();
    return data;
}

}  // namespace tegra::va
