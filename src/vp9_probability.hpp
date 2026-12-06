#pragma once

#include <array>
#include <cstddef>
#include <vector>

namespace tegra {

struct Vp9Frame;

using Vp9ProbabilityTable = std::array<std::byte, 3744>;
using Vp9EntropyCounts = std::array<std::byte, 13264>;

enum class Vp9ReferenceMode { single, compound, select };

struct Vp9ForwardProbabilities {
    Vp9ProbabilityTable table;
    Vp9ReferenceMode reference_mode = Vp9ReferenceMode::single;
    unsigned fixed_reference = 0;
    std::array<unsigned, 2> variable_references{};
};

// Verify header consumption without depending on a decoded picture's counts.
void validate_vp9_forward_header(const std::vector<std::byte> &packet, const Vp9Frame &frame);

// Keep entropy updates tentative until the picture has decoded.
class Vp9ForwardContexts {
public:
    Vp9ForwardProbabilities prepare(const std::vector<std::byte> &packet,
                                    const Vp9Frame &frame) const;
    void commit(const Vp9Frame &frame, const Vp9ForwardProbabilities &probabilities,
                const Vp9EntropyCounts *counts = nullptr);

private:
    const Vp9ProbabilityTable &base_context(const Vp9Frame &frame) const;

    bool previous_key_ = false;
    std::array<Vp9ProbabilityTable, 4> contexts_{};
    enum class ContextState { unavailable, defaults, saved };
    std::array<ContextState, 4> context_state_{};
};

// Build the Xavier hardware layout after the key frame's forward updates.
Vp9ProbabilityTable vp9_keyframe_probabilities(const std::vector<std::byte> &packet);
Vp9ProbabilityTable vp9_xavier_keyframe_encode_probabilities();

}  // namespace tegra
