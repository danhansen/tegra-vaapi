#pragma once

#include <array>
#include <cstddef>
#include <optional>

namespace tegra {

struct NvencHevcReference {
    unsigned picture_slot;
    unsigned poc;
};

struct NvencHevcReferenceControls {
    std::array<std::byte, 0xa8> temporal;
    std::array<std::byte, 16> relocation_indices;
    unsigned negative_delta_minus1, positive_delta_minus1;
};

NvencHevcReferenceControls pack_nvenc_hevc_references(unsigned poc,
    std::optional<NvencHevcReference> past, std::optional<NvencHevcReference> future = std::nullopt);

}  // namespace tegra
