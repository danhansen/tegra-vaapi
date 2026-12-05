#pragma once

#include <array>
#include <cstddef>
#include <vector>

namespace tegra {

struct Vp9Frame;

using Vp9ProbabilityTable = std::array<std::byte, 3744>;

enum class Vp9ReferenceMode { single, compound, select };

struct Vp9ForwardProbabilities {
    Vp9ProbabilityTable table;
    Vp9ReferenceMode reference_mode = Vp9ReferenceMode::single;
    unsigned fixed_reference = 0;
    std::array<unsigned, 2> variable_references{};
};

// Keep forward entropy updates tentative until the picture has decoded.
class Vp9ForwardContexts {
public:
    Vp9ForwardProbabilities prepare(const std::vector<std::byte> &packet,
                                    const Vp9Frame &frame) const;
    void commit(const Vp9Frame &frame, const Vp9ForwardProbabilities &probabilities);

private:
    std::array<Vp9ProbabilityTable, 4> contexts_{};
    std::array<bool, 4> initialized_{};
};

// Build the Xavier hardware layout after the key frame's forward updates.
Vp9ProbabilityTable vp9_keyframe_probabilities(const std::vector<std::byte> &packet);

}  // namespace tegra
