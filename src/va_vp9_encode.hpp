#pragma once

#include "nvenc_vp9.hpp"

#include <optional>

#include <va/va.h>
#include <va/va_enc_vp9.h>

namespace tegra::va {

struct Vp9EncodeParameters {
    unsigned width, height;
    bool key;
    unsigned filter, qindex;
};

struct Vp9EncodeInput {
    std::optional<VAEncSequenceParameterBufferVP9> sequence;
    std::optional<VAEncPictureParameterBufferVP9> picture;

    VAStatus append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes);
    Vp9EncodeParameters finish(const VAEncSequenceParameterBufferVP9 &seq) const;
};

} // namespace tegra::va
