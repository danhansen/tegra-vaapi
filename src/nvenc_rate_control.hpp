#pragma once

#include <limits>
#include <optional>
#include <stdexcept>
#include <tuple>

namespace tegra {

enum class NvencRateMode { vbr = 17, cbr = 18 };

struct NvencRateControl {
    NvencRateMode mode;
    unsigned target_bps, peak_bps, buffer_bits, fps_256, intra_period;
    std::optional<unsigned> initial_fullness{};
    unsigned initial_qp = 0, min_qp = 0, max_qp = 0;

    void validate(unsigned max_intra_period) const;
    bool operator==(const NvencRateControl &other) const;
    bool operator!=(const NvencRateControl &other) const { return !(*this == other); }
};

inline void NvencRateControl::validate(unsigned max_intra_period) const
{
    const unsigned maximum = max_qp ? max_qp : 51U;
    if ((mode != NvencRateMode::vbr && mode != NvencRateMode::cbr) ||
        !target_bps || target_bps > peak_bps || peak_bps > 120'000'000 ||
        !buffer_bits || buffer_bits > std::numeric_limits<int>::max() / 16U ||
        (initial_fullness && *initial_fullness > buffer_bits) ||
        fps_256 < 256 || fps_256 > 240U * 256 ||
        !intra_period || intra_period > max_intra_period ||
        min_qp > maximum || maximum > 51 ||
        (initial_qp && (initial_qp < min_qp || initial_qp > maximum)) ||
        (mode == NvencRateMode::cbr && target_bps != peak_bps))
        throw std::invalid_argument("invalid Xavier NVENC rate control");
}

inline bool NvencRateControl::operator==(const NvencRateControl &other) const
{
    return std::tie(mode, target_bps, peak_bps, buffer_bits, fps_256, intra_period,
                    initial_fullness, initial_qp, min_qp, max_qp) ==
           std::tie(other.mode, other.target_bps, other.peak_bps, other.buffer_bits,
                    other.fps_256, other.intra_period, other.initial_fullness,
                    other.initial_qp, other.min_qp, other.max_qp);
}

}  // namespace tegra
