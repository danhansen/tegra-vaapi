#include "va_jpeg_decode.hpp"

#include <algorithm>
#include <cstring>
#include <numeric>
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

template<std::size_t N>
JpegDecodeHuffman read_huffman(const unsigned char (&counts)[16], const unsigned char (&symbols)[N], bool ac)
{
    const auto size = std::accumulate(std::begin(counts), std::end(counts), 0U);
    if (size > N)
        throw std::invalid_argument("JPEG VA Huffman table exceeds its buffer");
    JpegDecodeHuffman table{};
    std::copy_n(counts, 16, table.counts.begin());
    table.symbols.assign(symbols, symbols + size);
    jpeg_validate_decode_huffman(table, ac);
    return table;
}

} // namespace

VAStatus JpegDecodeInput::append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAPictureParameterBufferType: return read_parameter(picture, size, bytes);
    case VAIQMatrixBufferType: return read_parameter(quant, size, bytes);
    case VAHuffmanTableBufferType: return read_parameter(huffman, size, bytes);
    case VASliceParameterBufferType: return read_parameter(scan, size, bytes);
    case VASliceDataBufferType:
        if (!packet.empty() || bytes.empty() || size != bytes.size())
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        packet = bytes;
        return VA_STATUS_SUCCESS;
    default: return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

JpegDecodeData JpegDecodeInput::finish()
{
    if (!picture || !scan || packet.empty())
        throw std::invalid_argument("incomplete VA JPEG decode input");
    const auto &p = *picture;
    const auto &s = *scan;
    if (p.color_space || p.rotation != VA_ROTATION_NONE || p.crop_rectangle.x || p.crop_rectangle.y ||
        (p.crop_rectangle.width && p.crop_rectangle.width != p.picture_width) ||
        (p.crop_rectangle.height && p.crop_rectangle.height != p.picture_height) ||
        (p.num_components != 3 && p.num_components != 1) || s.num_components != p.num_components ||
        s.slice_data_flag != VA_SLICE_DATA_FLAG_ALL || s.slice_horizontal_position || s.slice_vertical_position)
        throw std::invalid_argument("unsupported JPEG VA frame or scan");

    JpegDecodeImage image{};
    image.width = p.picture_width;
    image.height = p.picture_height;
    image.components = p.num_components;
    image.restart = s.restart_interval;
    for (unsigned i = 0; i < image.components; ++i) {
        const auto &component = p.components[i];
        const auto &scan_component = s.components[i];
        if (scan_component.component_selector != component.component_id ||
            std::any_of(std::begin(p.components), std::begin(p.components) + i,
                        [&](const auto &other) { return other.component_id == component.component_id; }) ||
            component.quantiser_table_selector >= 4 ||
            scan_component.dc_table_selector >= 4 || scan_component.ac_table_selector >= 4)
            throw std::invalid_argument("unsupported JPEG VA component order or table selector");
        image.planes[i] = {component.component_id, component.h_sampling_factor, component.v_sampling_factor,
                           component.quantiser_table_selector,
                           scan_component.dc_table_selector, scan_component.ac_table_selector};
        image.scan_order[i] = i;
    }
    image.sampling = jpeg_sampling(image);
    nvjpg_decode_layout(image);
    const auto mcu_width = image.planes[0].horizontal * 8, mcu_height = image.planes[0].vertical * 8;
    const auto mcus = ((image.width + mcu_width - 1) / mcu_width) * ((image.height + mcu_height - 1) / mcu_height);
    if (s.num_mcus != mcus)
        throw std::invalid_argument("invalid JPEG VA MCU count");
    if (quant)
        for (unsigned i = 0; i < 4; ++i)
            if (quant->load_quantiser_table[i]) {
                JpegDecodeTables::Quantizer steps;
                std::copy_n(quant->quantiser_table[i], steps.size(), steps.begin());
                // Some clients mark zero-filled, unused slots as loaded.
                if (std::all_of(steps.begin(), steps.end(), [](auto step) { return step == 0; }))
                    continue;
                if (std::find(steps.begin(), steps.end(), 0) != steps.end())
                    throw std::invalid_argument("zero JPEG VA quantization step");
                image.tables.quant[i] = steps;
            }
    if (huffman)
        for (unsigned i = 0; i < 2; ++i)
            if (huffman->load_huffman_table[i]) {
                const auto &table = huffman->huffman_table[i];
                image.tables.dc[i] = read_huffman(table.num_dc_codes, table.dc_values, false);
                image.tables.ac[i] = read_huffman(table.num_ac_codes, table.ac_values, true);
            }
    jpeg_validate_scan(packet, image, s.slice_data_offset, s.slice_data_size);
    return {std::move(image), std::move(packet)};
}

void merge_jpeg_decode_tables(JpegDecodeImage &image, const JpegDecodeTables &previous)
{
    for (unsigned i = 0; i < image.tables.quant.size(); ++i) {
        if (!image.tables.quant[i])
            image.tables.quant[i] = previous.quant[i];
        if (!image.tables.dc[i])
            image.tables.dc[i] = previous.dc[i];
        if (!image.tables.ac[i])
            image.tables.ac[i] = previous.ac[i];
    }
}

} // namespace tegra::va
