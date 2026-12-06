#include "va_mpeg4.hpp"

#include "nvdec_mpeg2.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace tegra::va {
namespace {

template<class T>
VAStatus read_record(std::optional<T> &record, unsigned size, const std::vector<std::byte> &bytes)
{
    if (record || size != sizeof(T) || bytes.size() != sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    record.emplace();
    std::memcpy(&*record, bytes.data(), sizeof(T));
    return VA_STATUS_SUCCESS;
}

class VopHeader {
public:
    void put(unsigned value, unsigned width)
    {
        for (unsigned bit = width; bit > 0; --bit) {
            if (!used_)
                data_.push_back(std::byte{0});
            if ((value >> (bit - 1)) & 1)
                data_.back() |= static_cast<std::byte>(0x80U >> used_);
            used_ = (used_ + 1) % 8;
        }
    }

    std::vector<std::byte> append(const std::vector<std::byte> &payload, unsigned macroblock_offset)
    {
        if (used_ != macroblock_offset)
            throw std::logic_error("MPEG-4 header changed the macroblock bit alignment");
        auto first = payload.begin();
        if (used_) {
            data_.back() |= *first & static_cast<std::byte>(0xffU >> used_);
            ++first;
        }
        data_.insert(data_.end(), first, payload.end());
        return std::move(data_);
    }

private:
    std::vector<std::byte> data_{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0xb6}};
    unsigned used_ = 0;
};

std::vector<std::byte> make_vop(const Mpeg4Picture &p, const VASliceParameterBufferMPEG4 &slice,
                                unsigned dc_threshold, const std::vector<std::byte> &payload)
{
    VopHeader header;
    const unsigned type_bits = p.type == 1 ? 4 : p.type == 2 ? 6 : 0;
    const unsigned natural_size = 14 + p.time_bits + type_bits + (p.interlaced ? 2 : 0);
    const unsigned modulo = (8 + slice.macroblock_offset - natural_size % 8) % 8;

    // VA supplies reference distances separately but omits the absolute
    // VOP time. Use a synthetic time field of the correct width. Align
    // the reconstructed header with the original partial payload byte.
    header.put(p.type, 2);
    header.put((1U << modulo) - 1, modulo);
    header.put(0, 1);
    header.put(1, 1);
    header.put(0, p.time_bits);
    header.put(1, 1);
    header.put(1, 1); // Coded VOP.
    if (p.type == 1)
        header.put(p.rounding, 1);
    header.put(dc_threshold, 3);
    if (p.interlaced) {
        header.put(p.top_field_first, 1);
        header.put(p.alternate_scan, 1);
    }
    header.put(slice.quant_scale, 5);
    if (p.type != 0)
        header.put(p.forward_code, 3);
    if (p.type == 2)
        header.put(p.backward_code, 3);
    return header.append(payload, slice.macroblock_offset);
}

} // namespace

VAStatus Mpeg4Input::append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAPictureParameterBufferType: {
        const auto result = read_record(parameters_, element_size, bytes);
        if (result != VA_STATUS_SUCCESS)
            return result;
        const auto &p = *parameters_;
        const auto &vol = p.vol_fields.bits;
        const auto &vop = p.vop_fields.bits;
        if (!NvdecMpeg2::supports_mpeg4_extent(p.vop_width, p.vop_height) || !p.vop_time_increment_resolution ||
            p.quant_precision != 5 || vol.short_video_header || vol.chroma_format != 1 ||
            !vol.obmc_disable || vol.sprite_enable || p.no_of_sprite_warping_points ||
            vol.data_partitioned || vol.reversible_vlc || vop.vop_coding_type > 2 ||
            (!vol.interlaced && (vop.top_field_first || vop.alternate_vertical_scan_flag)))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if ((vop.vop_coding_type != 0 && p.forward_reference_picture == VA_INVALID_SURFACE) ||
            (vop.vop_coding_type == 2 && p.backward_reference_picture == VA_INVALID_SURFACE))
            return VA_STATUS_ERROR_INVALID_SURFACE;
        return VA_STATUS_SUCCESS;
    }
    case VAIQMatrixBufferType:
        return read_record(matrices_, element_size, bytes);
    case VASliceParameterBufferType:
        if (!parameters_)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        return read_record(slice_, element_size, bytes);
    case VASliceDataBufferType: {
        if (!slice_ || !payload_.empty() || slice_->slice_data_flag != VA_SLICE_DATA_FLAG_ALL ||
            slice_->macroblock_number || slice_->macroblock_offset > 7 ||
            slice_->quant_scale < 1 || slice_->quant_scale > 31)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        const auto offset = static_cast<std::size_t>(slice_->slice_data_offset);
        const auto size = static_cast<std::size_t>(slice_->slice_data_size);
        if (!size || offset > bytes.size() || size > bytes.size() - offset ||
            size > NvdecMpeg2::max_mpeg4_payload_bytes(parameters_->vop_width, parameters_->vop_height))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        payload_.assign(bytes.begin() + offset, bytes.begin() + offset + size);
        return VA_STATUS_SUCCESS;
    }
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

std::array<VASurfaceID, 2> Mpeg4Input::references() const
{
    const auto &p = parameters_.value();
    const auto type = p.vop_fields.bits.vop_coding_type;
    return {type ? p.forward_reference_picture : VA_INVALID_SURFACE,
            type == 2 ? p.backward_reference_picture : VA_INVALID_SURFACE};
}

Mpeg4DecodeData Mpeg4Input::finish(unsigned width, unsigned height) const
{
    if (!parameters_ || !slice_ || payload_.empty())
        throw std::invalid_argument("incomplete VA MPEG-4 picture");

    const auto &p = *parameters_;
    const auto &vol = p.vol_fields.bits;
    const auto &vop = p.vop_fields.bits;
    if (p.vop_width != width || p.vop_height != height)
        throw std::invalid_argument("VA MPEG-4 picture dimensions differ from its context");

    Mpeg4Picture picture;
    picture.width = width;
    picture.height = height;
    picture.type = vop.vop_coding_type;
    picture.time_resolution = p.vop_time_increment_resolution;
    picture.time_bits = mpeg4_time_bits(picture.time_resolution);
    picture.resync_disabled = vol.resync_marker_disable;
    picture.matrix_quantization = vol.quant_type;
    picture.quarter_sample = vol.quarter_sample;
    picture.rounding = picture.type == 1 && vop.vop_rounding_type;
    picture.interlaced = vol.interlaced;
    picture.top_field_first = vop.top_field_first;
    picture.alternate_scan = vop.alternate_vertical_scan_flag;
    if (picture.type != 0)
        picture.forward_code = p.vop_fcode_forward;
    if (picture.type == 2) {
        if (p.TRB <= 0 || p.TRD <= p.TRB)
            throw std::invalid_argument("invalid VA MPEG-4 B-VOP reference distances");
        picture.past_distance = p.TRB;
        picture.reference_distance = p.TRD;
        picture.backward_code = p.vop_fcode_backward;
    }
    if (!picture.forward_code || picture.forward_code > 7 ||
        !picture.backward_code || picture.backward_code > 7)
        throw std::invalid_argument("invalid VA MPEG-4 f_code");

    if (picture.matrix_quantization) {
        if (!matrices_ || matrices_->load_intra_quant_mat != 1 || matrices_->load_non_intra_quant_mat != 1)
            throw std::invalid_argument("VA MPEG-4 matrix quantization requires explicit weights");
        Mpeg2Matrix scan{};
        std::copy_n(matrices_->intra_quant_mat, scan.size(), scan.begin());
        picture.intra = mpeg2_matrix_to_raster(scan);
        std::copy_n(matrices_->non_intra_quant_mat, scan.size(), scan.begin());
        picture.non_intra = mpeg2_matrix_to_raster(scan);
    } else {
        picture.intra.fill(16);
        picture.non_intra.fill(16);
    }

    // A complete VOP payload includes any MPEG-4 video-packet headers.
    // NVDEC consumes their resync markers in-band.
    auto coded = make_vop(picture, *slice_, vop.intra_dc_vlc_thr, payload_);
    if (coded.size() > NvdecMpeg2::max_mpeg4_payload_bytes(width, height))
        throw std::invalid_argument("VA MPEG-4 VOP exceeds the transport buffer");
    return {picture, std::move(coded), references()};
}

} // namespace tegra::va
