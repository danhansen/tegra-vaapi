#pragma once

#include "nvjpg_encode.hpp"

#include <optional>

#include <va/va.h>
#include <va/va_enc_jpeg.h>

namespace tegra::va {

struct JpegEncodeParameters {
    JpegQuantization quant;
    std::vector<std::byte> header;
};

struct JpegEncodeInput {
    std::optional<VAEncPictureParameterBufferJPEG> picture;
    std::optional<VAEncSliceParameterBufferJPEG> scan;
    std::optional<VAQMatrixBufferJPEG> quant;
    std::optional<VAHuffmanTableBufferJPEGBaseline> huffman;
    std::optional<VAEncPackedHeaderParameterBuffer> packed_parameter;
    std::vector<std::byte> packed;

    VAStatus append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes);
    JpegEncodeParameters finish(unsigned width, unsigned height, bool packed_enabled) const;
};

} // namespace tegra::va
