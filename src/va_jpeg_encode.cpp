#include "va_jpeg_encode.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace tegra::va {
namespace {
template<class T>
VAStatus read_parameter(std::optional<T> &value, unsigned size, const std::vector<std::byte> &bytes)
{
    if (value || size != sizeof(T) || bytes.size() != sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    value.emplace();
    std::memcpy(&*value, bytes.data(), sizeof(T));
    return VA_STATUS_SUCCESS;
}

void validate_huffman(const VAHuffmanTableBufferJPEGBaseline &supplied)
{
    const auto standard = jpeg_standard_huffman();
    for (unsigned i = 0; i < standard.size(); ++i) {
        if (!supplied.load_huffman_table[i])
            continue;
        const auto &table = supplied.huffman_table[i];
        if (!std::equal(std::begin(table.num_dc_codes), std::end(table.num_dc_codes), standard[i].dc_lengths.begin()) ||
            !std::equal(std::begin(table.num_ac_codes), std::end(table.num_ac_codes), standard[i].ac_lengths.begin()) ||
            !std::equal(std::begin(table.dc_values), std::end(table.dc_values), standard[i].dc_symbols.begin()) ||
            !std::equal(std::begin(table.ac_values), std::end(table.ac_values), standard[i].ac_symbols.begin()))
            throw std::invalid_argument("expected Annex K JPEG Huffman tables");
    }
}
} // namespace

VAStatus JpegEncodeInput::append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAEncPictureParameterBufferType: return read_parameter(picture, size, bytes);
    case VAEncSliceParameterBufferType: return read_parameter(scan, size, bytes);
    case VAQMatrixBufferType: return read_parameter(quant, size, bytes);
    case VAHuffmanTableBufferType: return read_parameter(huffman, size, bytes);
    case VAEncMiscParameterBufferType: {
        VAEncMiscParameterType type{};
        if (size != sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterFrameRate) ||
            bytes.size() != size)
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        std::memcpy(&type, bytes.data(), sizeof(type));
        if (type != VAEncMiscParameterTypeFrameRate)
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        VAEncMiscParameterFrameRate rate{};
        std::memcpy(&rate, bytes.data() + sizeof(VAEncMiscParameterBuffer), sizeof(rate));
        if (!(rate.framerate & 0xffff) || rate.framerate_flags.value)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        return VA_STATUS_SUCCESS;
    }
    case VAEncPackedHeaderParameterBufferType: return read_parameter(packed_parameter, size, bytes);
    case VAEncPackedHeaderDataBufferType:
        if (!packed_parameter || !packed.empty() || bytes.size() != size || size < 4 || size > 8192 ||
            packed_parameter->type != VAEncPackedHeaderRawData || packed_parameter->bit_length != size * 8)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        packed = bytes;
        return VA_STATUS_SUCCESS;
    default: return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

JpegEncodeParameters JpegEncodeInput::finish(unsigned width, unsigned height, bool packed_enabled) const
{
    if (!picture || !scan || (packed_enabled && packed.empty()) || (packed_parameter && packed.empty()))
        throw std::invalid_argument("incomplete JPEG encode parameters");
    const auto &p = *picture;
    const auto &flags = p.pic_flags.bits;
    if (p.picture_width != width || p.picture_height != height || p.sample_bit_depth != 8 ||
        p.num_scan != 1 || p.num_components != 3 || !flags.huffman || flags.profile ||
        flags.progressive || flags.differential || scan->restart_interval || scan->num_components != 3)
        throw std::invalid_argument("expected one 8-bit baseline JPEG interleaved scan");
    const JpegComponents components{p.component_id[0], p.component_id[1], p.component_id[2]};
    if (components[0] == components[1] || components[0] == components[2] || components[1] == components[2])
        throw std::invalid_argument("duplicate JPEG component identifier");
    for (unsigned i = 0; i < components.size(); ++i) {
        const auto &s = scan->components[i];
        if (s.component_selector != components[i] || p.quantiser_table_selector[i] != (i != 0) ||
            s.dc_table_selector != (i != 0) || s.ac_table_selector != (i != 0))
            throw std::invalid_argument("unsupported JPEG component or table selection");
    }
    if (huffman)
        validate_huffman(*huffman);
    auto tables = jpeg_standard_quantizers();
    if (quant) {
        if (quant->load_lum_quantiser_matrix)
            std::copy_n(quant->lum_quantiser_matrix, 64, tables[0].begin());
        if (quant->load_chroma_quantiser_matrix)
            std::copy_n(quant->chroma_quantiser_matrix, 64, tables[1].begin());
    }
    tables = jpeg_scale_quantizers(std::move(tables), p.quality);
    if (packed.empty())
        return {tables, nvjpg_jpeg_header(width, height, tables, components)};
    nvjpg_validate_packed_header(packed, width, height, tables, components);
    return {tables, packed};
}

} // namespace tegra::va
