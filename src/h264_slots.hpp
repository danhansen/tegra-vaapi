#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace tegra {

// Per decoder-session mapping of client picture identities to the 17 stable
// reconstruction and colocated-data indices. Update it only on completion.
class H264Slots {
public:
    using PictureId = std::uint32_t;
    static constexpr unsigned slot_count = 17;

    class Plan {
    public:
        unsigned destination() const { return destination_; }
        const std::vector<unsigned> &reference_slots() const { return refs_; }

    private:
        friend class H264Slots;
        std::array<PictureId, slot_count> pictures_{};
        std::vector<unsigned> refs_;
        unsigned destination_ = 0;
        std::uint64_t generation_ = 0;
        const H264Slots *owner_ = nullptr;
    };

    Plan plan(PictureId destination, const std::vector<PictureId> &refs, bool idr,
              bool reference = true) const;
    void commit(const Plan &plan);

private:
    std::array<PictureId, slot_count> pictures_{};
    std::uint64_t generation_ = 0;
};

}  // namespace tegra
