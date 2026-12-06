#include "va_vc1.hpp"
#include "nvdec_mpeg2.hpp"

#include <cstring>
#include <stdexcept>

namespace tegra::va {
namespace {

constexpr auto invalid = VA_STATUS_ERROR_INVALID_PARAMETER;

constexpr unsigned field_interlace = 2;

unsigned mb_height(const VAPictureParameterBufferVC1 &picture)
{
    if (picture.picture_fields.bits.frame_coding_mode == field_interlace)
        return (picture.coded_height + 31U) / 32;
    return (picture.coded_height + 15U) / 16;
}

unsigned picture_type(const VAPictureParameterBufferVC1 &picture)
{
    const auto type = picture.picture_fields.bits.picture_type;
    if (picture.picture_fields.bits.frame_coding_mode == field_interlace) {
        // FPTYPE enumerates field pairs. FFmpeg uses the homogeneous pair
        // values for the type of each individually submitted field.
        if (type < 4) {
            const auto bit = picture.picture_fields.bits.is_first_field ? 1 : 0;
            return 1 + ((type >> bit) & 1);
        }
        return 3;
    }
    return type == 4 ? 2 : type + 1;
}

} // namespace

VAStatus Vc1Input::append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes)
{
    if (type == VAPictureParameterBufferType) {
        if (parameters_ || element_size != sizeof(VAPictureParameterBufferVC1) || bytes.size() != element_size)
            return invalid;
        auto &p = parameters_.emplace();
        std::memcpy(&p, bytes.data(), sizeof(p));
        const auto &s = p.sequence_fields.bits;
        const auto &f = p.picture_fields.bits;
        const auto expected_profile = static_cast<unsigned>(profile_);
        const bool field = f.frame_coding_mode == field_interlace;
        if (!vc1_extent(p.coded_width, p.coded_height) || s.profile != expected_profile ||
            (s.interlace && profile_ != Vc1Profile::advanced) ||
            f.frame_coding_mode > field_interlace || (f.frame_coding_mode && !s.interlace) ||
            (s.rangered && profile_ != Vc1Profile::main) || (p.range_reduction_frame && !s.rangered) ||
            (p.range_mapping_fields.value && profile_ != Vc1Profile::advanced) || p.picture_resolution_index ||
            (field ? f.picture_type > 4 : (f.picture_type > 2 && f.picture_type != 4)) ||
            p.inloop_decoded_picture != VA_INVALID_SURFACE)
            return invalid;
        if ((picture_type(p) >= 2 && !is_second_p_field() && p.forward_reference_picture == VA_INVALID_SURFACE) ||
            (picture_type(p) == 3 && p.backward_reference_picture == VA_INVALID_SURFACE))
            return VA_STATUS_ERROR_INVALID_SURFACE;
        return VA_STATUS_SUCCESS;
    }
    if (!parameters_)
        return invalid;
    switch (type) {
    case VABitPlaneBufferType:
        // NVDEC reads the compressed bitplanes from the original headers.
        return !bytes.empty() && bytes.size() <= mb_height(*parameters_) *
            ((parameters_->coded_width + 15U) / 16) ? VA_STATUS_SUCCESS : invalid;
    case VASliceParameterBufferType:
        if (element_size != sizeof(VASliceParameterBufferVC1) || bytes.empty() ||
            bytes.size() % element_size || bytes.size() / element_size > mb_height(*parameters_) - pending_.size())
            return invalid;
        for (std::size_t offset = 0; offset < bytes.size(); offset += element_size) {
            pending_.emplace_back();
            std::memcpy(&pending_.back(), bytes.data() + offset, element_size);
        }
        return VA_STATUS_SUCCESS;
    case VASliceDataBufferType:
        return append_slices(bytes);
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

VAStatus Vc1Input::append_slices(const std::vector<std::byte> &bytes)
{
    if (pending_.empty())
        return invalid;
    const auto max_frame_bytes = NvdecMpeg2::max_vc1_payload_bytes(parameters_->coded_width,
                                                                  parameters_->coded_height);
    std::size_t previous_end = 0;
    for (const auto &slice : pending_) {
        const auto offset = static_cast<std::size_t>(slice.slice_data_offset);
        const auto size = static_cast<std::size_t>(slice.slice_data_size);
        const auto row = slice.slice_vertical_position;
        if (slice.slice_data_flag != VA_SLICE_DATA_FLAG_ALL || !size ||
            offset < previous_end || offset > bytes.size() || size > bytes.size() - offset ||
            size + 4 > max_frame_bytes - annex_b_.size() ||
            slice.macroblock_offset > std::uint64_t(size) * 8 || row >= mb_height(*parameters_) ||
            (last_row_ ? profile_ != Vc1Profile::advanced || row <= *last_row_ : row != 0))
            return invalid;
        const auto &picture = parameters_->picture_fields.bits;
        const bool second = picture.frame_coding_mode == field_interlace && !picture.is_first_field;
        const auto nal = last_row_ ? std::byte{0x0b} : second ? std::byte{0x0c} : std::byte{0x0d};
        const auto start = bytes.begin() + offset;
        if (profile_ == Vc1Profile::advanced && size >= 4 && start[0] == std::byte{0} && start[1] == std::byte{0} && start[2] == std::byte{1}) {
            if (start[3] != nal || size == 4)
                return invalid;
        } else {
            annex_b_.insert(annex_b_.end(), {std::byte{0}, std::byte{0}, std::byte{1}, nal});
        }
        annex_b_.insert(annex_b_.end(), start, start + size);
        last_row_ = row;
        previous_end = offset + size;
    }
    pending_.clear();
    return VA_STATUS_SUCCESS;
}

std::array<VASurfaceID, 2> Vc1Input::references() const
{
    const auto &p = parameters_.value();
    const auto type = picture_type(p);
    return {type >= 2 ? p.forward_reference_picture : VA_INVALID_SURFACE,
            type == 3 ? p.backward_reference_picture : VA_INVALID_SURFACE};
}

bool Vc1Input::is_second_p_field() const
{
    const auto &p = parameters_.value();
    return p.picture_fields.bits.frame_coding_mode == field_interlace &&
           !p.picture_fields.bits.is_first_field && picture_type(p) == 2;
}

Vc1DecodeData Vc1Input::finish(unsigned width, unsigned height)
{
    if (!parameters_ || annex_b_.empty() || !pending_.empty())
        throw std::invalid_argument("incomplete VA VC-1 picture");
    const auto &p = *parameters_;
    if (p.coded_width != width || p.coded_height != height)
        throw std::invalid_argument("VA VC-1 coded size changed within the context");
    const auto &s = p.sequence_fields.bits;
    Vc1Picture picture;
    picture.profile = profile_;
    picture.width = width;
    picture.height = height;
    picture.type = picture_type(p);
    picture.dquant = p.pic_quantizer_fields.bits.dquant;
    picture.quantizer = p.pic_quantizer_fields.bits.quantizer;
    picture.multires = s.multires;
    picture.syncmarker = s.syncmarker;
    picture.max_b_frames = s.max_b_frames;
    picture.pulldown = s.pulldown;
    picture.tfcntr = s.tfcntrflag;
    picture.finterp = s.finterpflag;
    picture.psf = s.psf;
    picture.panscan = p.entrypoint_fields.bits.panscan_flag;
    picture.refdist = p.reference_fields.bits.reference_distance_flag;
    picture.extended_mv = p.mv_fields.bits.extended_mv_flag;
    picture.overlap = s.overlap;
    picture.vstransform = p.transform_fields.bits.variable_sized_transform_flag;
    picture.loopfilter = p.entrypoint_fields.bits.loopfilter;
    picture.fastuvmc = p.fast_uvmc_flag;
    picture.interlace = s.interlace;
    picture.extended_dmv = p.mv_fields.bits.extended_dmv_flag;
    picture.range_reduction = s.rangered;
    picture.reduced_range = p.range_reduction_frame;
    if (p.range_mapping_fields.bits.luma_flag)
        picture.luma_range = p.range_mapping_fields.bits.luma;
    if (p.range_mapping_fields.bits.chroma_flag)
        picture.chroma_range = p.range_mapping_fields.bits.chroma;
    const auto &f = p.picture_fields.bits;
    const auto field = f.frame_coding_mode != field_interlace ? Vc1Field::none
        : f.is_first_field ? Vc1Field::first : Vc1Field::second;
    if (field != Vc1Field::second && picture.interlace) {
        const auto lead = std::to_integer<unsigned>(annex_b_[4]) >> 6;
        const auto mode = lead < 2 ? 0U : lead == 2 ? 1U : field_interlace;
        if (mode != f.frame_coding_mode)
            throw std::invalid_argument("VC-1 coding mode disagrees with the bitstream");
    }
    return {picture, std::move(annex_b_), references(), field, bool(f.top_field_first), {}};
}

} // namespace tegra::va
