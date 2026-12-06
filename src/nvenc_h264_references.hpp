#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace tegra {

struct NvencH264Reference {
    unsigned slot;
    std::int16_t poc_in_frames;
};

using NvencH264ReferenceList = std::array<std::optional<NvencH264Reference>, 8>;

// Progressive NVENC 7.0 picture reference block at setup offset 0xc8.
std::array<std::byte, 0xa8> pack_nvenc_h264_references(
    std::int16_t poc_in_frames, const NvencH264ReferenceList &l0,
    const NvencH264ReferenceList &l1);

}  // namespace tegra
