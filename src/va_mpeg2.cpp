#include "va_mpeg2.hpp"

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

bool matches_macroblock_offset(const std::byte *data, std::size_t size, const VASliceParameterBufferMPEG2 &slice)
{
    const auto first = std::to_integer<unsigned>(data[4]);
    if (slice.intra_slice_flag != static_cast<int>((first >> 2) & 1))
        return false;
    if (!slice.intra_slice_flag)
        return slice.macroblock_offset == 38;

    const auto bits = size * 8;
    // The intra-slice extension occupies eight bits, followed by an
    // extra_bit_slice flag and up to eight information bits per flag.
    for (std::size_t position = 46; position < bits; position += 9) {
        const auto current = std::to_integer<unsigned>(data[position / 8]);
        if (!(current & (0x80 >> (position % 8))))
            return slice.macroblock_offset == position + 1;
    }
    return false;
}

Mpeg2Matrix matrix(const std::uint8_t (&scan)[64])
{
    Mpeg2Matrix weights{};
    std::copy_n(scan, weights.size(), weights.begin());
    if (std::find(weights.begin(), weights.end(), 0) != weights.end())
        throw std::invalid_argument("VA MPEG-2 quantization matrix contains zero");
    return mpeg2_matrix_to_raster(weights);
}

} // namespace

VAStatus Mpeg2Input::append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAPictureParameterBufferType: {
        const auto result = read_record(parameters_, element_size, bytes);
        if (result != VA_STATUS_SUCCESS)
            return result;
        const auto &p = *parameters_;
        const auto &f = p.picture_coding_extension.bits;
        const bool field = f.picture_structure != 3;
        if (p.picture_coding_type < 1 || p.picture_coding_type > 3 || p.f_code < 0 || p.f_code > 0xffff ||
            !NvdecMpeg2::supports_extent(p.horizontal_size, p.vertical_size) ||
            !f.picture_structure || (field && (f.progressive_frame || f.frame_pred_frame_dct)))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if ((p.picture_coding_type >= 2 && p.forward_reference_picture == VA_INVALID_SURFACE &&
             !is_second_p_field()) ||
            (p.picture_coding_type == 3 && p.backward_reference_picture == VA_INVALID_SURFACE))
            return VA_STATUS_ERROR_INVALID_SURFACE;
        return VA_STATUS_SUCCESS;
    }
    case VAIQMatrixBufferType:
        return read_record(matrices_, element_size, bytes);
    case VASliceParameterBufferType: {
        const bool field = parameters_ && parameters_->picture_coding_extension.bits.picture_structure != 3;
        if (!parameters_ || bytes.empty() || element_size != sizeof(VASliceParameterBufferMPEG2) ||
            bytes.size() % element_size ||
            bytes.size() / element_size > NvdecMpeg2::max_slices(parameters_->horizontal_size, parameters_->vertical_size) /
                (field ? 2 : 1) - slices_.size() - pending_.size())
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        for (std::size_t offset = 0; offset < bytes.size(); offset += element_size) {
            pending_.emplace_back();
            std::memcpy(&pending_.back(), bytes.data() + offset, element_size);
        }
        return VA_STATUS_SUCCESS;
    }
    case VASliceDataBufferType:
        return append_slice_data(bytes);
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

VAStatus Mpeg2Input::append_slice_data(const std::vector<std::byte> &bytes)
{
    if (pending_.empty())
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto &p = *parameters_;
    const auto columns = (p.horizontal_size + 15U) / 16;
    const auto rows = mpeg2_frame_slice_rows(p.vertical_size) /
        (p.picture_coding_extension.bits.picture_structure == 3 ? 1 : 2);
    const auto limit = NvdecMpeg2::max_payload_bytes(p.horizontal_size, p.vertical_size);
    auto last_position = last_slice_position_;
    std::size_t batch_size = payload_size_, previous_end = 0;
    for (const auto &slice : pending_) {
        const auto offset = static_cast<std::size_t>(slice.slice_data_offset);
        const auto size = static_cast<std::size_t>(slice.slice_data_size);
        if (slice.slice_data_flag != VA_SLICE_DATA_FLAG_ALL || size < 5 ||
            offset < previous_end || offset > bytes.size() || size > bytes.size() - offset ||
            size > limit - batch_size ||
            slice.macroblock_offset < 38 || slice.macroblock_offset >= std::uint64_t(size) * 8 ||
            slice.slice_horizontal_position >= columns ||
            slice.slice_vertical_position >= rows)
            return VA_STATUS_ERROR_INVALID_PARAMETER;

        const auto *data = bytes.data() + offset;
        const auto row = std::to_integer<unsigned>(data[3]);
        const auto header = std::to_integer<unsigned>(data[4]);
        if (data[0] != std::byte{0} || data[1] != std::byte{0} || data[2] != std::byte{1} ||
            row != 1 + slice.slice_vertical_position || (header >> 3) == 0 ||
            slice.quantiser_scale_code != static_cast<int>(header >> 3) ||
            !matches_macroblock_offset(data, size, slice))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        const auto position = slice.slice_vertical_position * columns + slice.slice_horizontal_position;
        if (last_position && position <= *last_position)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        last_position = position;
        batch_size += size;
        previous_end = offset + size;
    }

    for (const auto &slice : pending_) {
        const auto first = bytes.begin() + slice.slice_data_offset;
        slices_.emplace_back(first, first + slice.slice_data_size);
    }
    pending_.clear();
    payload_size_ = batch_size;
    last_slice_position_ = last_position;
    return VA_STATUS_SUCCESS;
}

std::array<VASurfaceID, 2> Mpeg2Input::references() const
{
    const auto &p = parameters_.value();
    return {p.picture_coding_type >= 2 ? p.forward_reference_picture : VA_INVALID_SURFACE,
            p.picture_coding_type == 3 ? p.backward_reference_picture : VA_INVALID_SURFACE};
}

bool Mpeg2Input::is_second_p_field() const
{
    const auto &p = parameters_.value();
    return p.picture_coding_type == 2 && p.picture_coding_extension.bits.picture_structure != 3 &&
        !p.picture_coding_extension.bits.is_first_field;
}

Mpeg2DecodeData Mpeg2Input::finish(unsigned width, unsigned height) const
{
    if (!parameters_ || !matrices_ || slices_.empty() || !pending_.empty())
        throw std::invalid_argument("incomplete VA MPEG-2 picture");
    const auto &p = *parameters_;
    const auto &f = p.picture_coding_extension.bits;
    const auto &weights = *matrices_;
    if (p.horizontal_size != width || p.vertical_size != height ||
        weights.load_intra_quantiser_matrix != 1 || weights.load_non_intra_quantiser_matrix != 1 ||
        (weights.load_chroma_intra_quantiser_matrix != 0 && weights.load_chroma_intra_quantiser_matrix != 1) ||
        (weights.load_chroma_non_intra_quantiser_matrix != 0 && weights.load_chroma_non_intra_quantiser_matrix != 1))
        throw std::invalid_argument("unqualified VA MPEG-2 dimensions or matrix flags");

    Mpeg2Picture picture;
    picture.width = width;
    picture.height = height;
    picture.type = p.picture_coding_type;
    picture.structure = static_cast<Mpeg2Structure>(f.picture_structure);
    picture.intra_dc_precision = f.intra_dc_precision;
    picture.frame_pred_frame_dct = f.frame_pred_frame_dct;
    picture.concealment_motion_vectors = f.concealment_motion_vectors;
    picture.intra_vlc_format = f.intra_vlc_format;
    picture.alternate_scan = f.alternate_scan;
    picture.q_scale_type = f.q_scale_type;
    picture.top_field_first = f.top_field_first;
    for (unsigned i = 0; i < picture.f_code.size(); ++i) {
        picture.f_code[i] = (static_cast<unsigned>(p.f_code) >> (12 - 4 * i)) & 15;
        if (!picture.f_code[i])
            throw std::invalid_argument("invalid VA MPEG-2 f_code");
    }
    picture.intra = matrix(weights.intra_quantiser_matrix);
    picture.non_intra = matrix(weights.non_intra_quantiser_matrix);
    if ((weights.load_chroma_intra_quantiser_matrix &&
         matrix(weights.chroma_intra_quantiser_matrix) != picture.intra) ||
        (weights.load_chroma_non_intra_quantiser_matrix &&
         matrix(weights.chroma_non_intra_quantiser_matrix) != picture.non_intra))
        throw std::invalid_argument("separate MPEG-2 chroma matrices have not been qualified");

    std::vector<Mpeg2SliceView> views;
    views.reserve(slices_.size());
    for (const auto &slice : slices_)
        views.push_back({slice.data(), slice.size()});
    // FFmpeg can leave the sequence-end code attached to the last slice.
    // The firmware packer supplies its own end records after all slices.
    constexpr std::array end{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0xb7}};
    auto &last = views.back();
    if (last.size >= 5 + end.size() && std::equal(end.begin(), end.end(), last.data + last.size - end.size()))
        last.size -= end.size();
    return {picture, mpeg2_slice_stream(views), references(), 0, bool(f.is_first_field), std::nullopt};
}

} // namespace tegra::va
