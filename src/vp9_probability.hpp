#pragma once

#include <array>
#include <cstddef>
#include <vector>

namespace tegra {

using Vp9ProbabilityTable = std::array<std::byte, 3744>;

// Build the Xavier hardware layout after the key frame's forward updates.
Vp9ProbabilityTable vp9_keyframe_probabilities(const std::vector<std::byte> &packet);

}  // namespace tegra
