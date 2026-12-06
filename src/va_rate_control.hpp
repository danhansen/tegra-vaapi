#pragma once

#include "nvenc_rate_control.hpp"

#include <cstdint>
#include <limits>
#include <va/va.h>

namespace tegra::va {

inline NvencRateControl va_rate_control(unsigned rc_mode, unsigned intra_period, unsigned max_intra_period,
                                       std::uint64_t fps_256, const VAEncMiscParameterRateControl &rate,
                                       const std::optional<VAEncMiscParameterHRD> &hrd)
{
    const bool cbr = rc_mode == VA_RC_CBR;
    // FFmpeg explicitly disables per-macroblock control. The native modes
    // adjust QP per row. The quality factors apply to other VA modes.
    constexpr unsigned supported_flags = 1U | (2U << 3);
    if ((!cbr && (!rate.target_percentage || rate.target_percentage > 100)) || rate.basic_unit_size ||
        (rate.rc_flags.value & ~supported_flags) || rate.target_frame_size)
        throw std::invalid_argument("unsupported VA rate-control parameters");
    const auto target = cbr ? rate.bits_per_second :
        static_cast<unsigned>(std::uint64_t(rate.bits_per_second) * rate.target_percentage / 100);
    const auto window = std::uint64_t(target) * rate.window_size / 1000;
    const auto buffer = hrd && hrd->buffer_size ? hrd->buffer_size :
        (window ? window : 2ULL * rate.bits_per_second);
    if (buffer > std::numeric_limits<unsigned>::max() || fps_256 > std::numeric_limits<unsigned>::max())
        throw std::invalid_argument("VA rate-control parameters overflow the firmware record");
    NvencRateControl control{
        cbr ? NvencRateMode::cbr : NvencRateMode::vbr,
        target, rate.bits_per_second, static_cast<unsigned>(buffer), static_cast<unsigned>(fps_256),
        intra_period, hrd && hrd->buffer_size ? std::optional<unsigned>{hrd->initial_buffer_fullness}
                                                       : std::nullopt,
        rate.initial_qp, rate.min_qp, rate.max_qp,
    };
    control.validate(max_intra_period);
    return control;
}

}  // namespace tegra::va
