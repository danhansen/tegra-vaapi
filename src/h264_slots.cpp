#include "h264_slots.hpp"

#include <algorithm>
#include <stdexcept>

namespace tegra {

H264Slots::Plan H264Slots::plan(PictureId destination, const std::vector<PictureId> &refs,
                                 bool idr, bool reference, unsigned paired_slot) const
{
    if (!destination || refs.size() >= slot_count || (idr && !refs.empty()) || paired_slot > slot_count)
        throw std::invalid_argument("invalid H.264 reference picture set");
    Plan next;
    next.owner_ = this;
    next.generation_ = generation_;
    next.refs_.reserve(refs.size());

    // Retain previous hardware slot numbers for references the client still
    // needs. A surface absent from the last committed set cannot return.
    for (const auto id : refs) {
        if (!id || (id == destination && paired_slot == slot_count))
            throw std::invalid_argument("invalid H.264 reference picture ID");
        const auto old = std::find(pictures_.begin(), pictures_.end(), id);
        if (old == pictures_.end())
            throw std::invalid_argument("H.264 reference picture is no longer available");
        const auto slot = static_cast<unsigned>(old - pictures_.begin());
        if (next.pictures_[slot])
            throw std::invalid_argument("duplicate H.264 reference picture");
        next.pictures_[slot] = id;
        next.refs_.push_back(slot);
        const auto entry = std::find(entries_.begin(), entries_.end(), id);
        if (entry != entries_.end())
            next.entries_[entry - entries_.begin()] = id;
    }

    // MBAFF temporal direct prediction uses the same DPB entries across
    // pictures. A reconstruction/motion slot and a DPB entry have different
    // capacities, so keep the entry assignment independent of the surface.
    next.ref_entries_.reserve(refs.size());
    for (const auto id : refs) {
        auto entry = std::find(next.entries_.begin(), next.entries_.end(), id);
        if (entry == next.entries_.end()) {
            entry = std::find(next.entries_.begin(), next.entries_.end(), 0);
            if (entry == next.entries_.end())
                throw std::logic_error("no unused H.264 DPB entry");
            *entry = id;
        }
        next.ref_entries_.push_back(static_cast<unsigned>(entry - next.entries_.begin()));
    }

    auto slot = std::find(next.pictures_.begin(), next.pictures_.end(), 0);
    if (paired_slot != slot_count) {
        slot = next.pictures_.begin() + paired_slot;
        if (*slot && *slot != destination)
            throw std::invalid_argument("H.264 field would overwrite a retained reference");
    }
    if (slot == next.pictures_.end())
        throw std::logic_error("no unused H.264 reconstruction slot");
    // A non-reference picture uses the spare slot for this job only.
    if (reference)
        *slot = destination;
    next.destination_ = static_cast<unsigned>(slot - next.pictures_.begin());
    return next;
}

void H264Slots::commit(const Plan &plan)
{
    if (plan.owner_ != this || plan.generation_ != generation_)
        throw std::invalid_argument("H.264 slot plan is stale or belongs to another session");
    pictures_ = plan.pictures_;
    entries_ = plan.entries_;
    ++generation_;
}

}  // namespace tegra
