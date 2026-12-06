#pragma once

#include "nvjpg_decode.hpp"

#include <va/va.h>
#include <va/va_dec_jpeg.h>

namespace tegra::va {

struct JpegDecodeData {
    JpegDecodeImage image;
    std::vector<std::byte> packet;
};

struct JpegDecodeInput {
    std::optional<VAPictureParameterBufferJPEGBaseline> picture;
    std::optional<VAIQMatrixBufferJPEGBaseline> quant;
    std::optional<VAHuffmanTableBufferJPEGBaseline> huffman;
    std::optional<VASliceParameterBufferJPEGBaseline> scan;
    std::vector<std::byte> packet;

    VAStatus append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes);
    JpegDecodeData finish();
};

void merge_jpeg_decode_tables(JpegDecodeImage &image, const JpegDecodeTables &previous);

} // namespace tegra::va
