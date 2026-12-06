#pragma once

#include "nvenc_vp9.hpp"
#include "vp9_rate_control.hpp"

#include <optional>

#include <va/va.h>
#include <va/va_enc_vp9.h>

namespace tegra::va {

struct Vp9EncodeParameters {
    unsigned width, height;
    bool key;
    unsigned filter, qindex, sharpness;
    std::optional<Vp9RateSettings> rate{};
    bool reset_rate = false;
};

struct Vp9EncodeInput {
    std::optional<VAEncSequenceParameterBufferVP9> sequence;
    std::optional<VAEncPictureParameterBufferVP9> picture;

    std::optional<unsigned> frame_rate;
    std::optional<VAEncMiscParameterRateControl> rate_control;
    std::optional<VAEncMiscParameterHRD> hrd;

    VAStatus append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes);
    Vp9EncodeParameters finish(const VAEncSequenceParameterBufferVP9 &seq, unsigned mode,
        const std::optional<unsigned> &previous_frame_rate,
        const std::optional<VAEncMiscParameterRateControl> &previous_rate,
        const std::optional<VAEncMiscParameterHRD> &previous_hrd) const;
};

} // namespace tegra::va
