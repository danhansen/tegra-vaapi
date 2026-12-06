#include "h264_slots.hpp"

#include <cstdlib>
#include <stdexcept>

#define CHECK(expression) do { if (!(expression)) std::abort(); } while (false)

int main()
{
    tegra::H264Slots slots;
    const auto first = slots.plan(10, {}, true);
    CHECK(first.destination() == 0);
    try {
        slots.plan(11, {10}, false);
        std::abort();
    } catch (const std::invalid_argument &) {}
    slots.commit(first);

    const auto second = slots.plan(11, {10}, false);
    CHECK(second.destination() == 1 && second.reference_slots().at(0) == 0);
    slots.commit(second);

    const auto third = slots.plan(12, {11}, false);
    CHECK(third.destination() == 0 && third.reference_slots().at(0) == 1);
    slots.commit(third);

    for (const auto &refs : {std::vector<unsigned>{10}, {11, 11}, {13}, {0}}) {
        try {
            slots.plan(13, refs, false);
            std::abort();
        } catch (const std::invalid_argument &) {}
    }
    const auto reordered = slots.plan(13, {11, 12}, false);
    CHECK(reordered.destination() == 2);
    CHECK(reordered.reference_slots() == (std::vector<unsigned>{1, 0}));
    CHECK(reordered.reference_entries() == (std::vector<unsigned>{0, 1}));
    slots.commit(reordered);

    const auto disposable = slots.plan(14, {11, 13}, false, false);
    CHECK(disposable.destination() == 0);
    slots.commit(disposable);
    try {
        slots.plan(15, {14}, false);
        std::abort();
    } catch (const std::invalid_argument &) {}
    CHECK(slots.plan(15, {11, 13}, false).destination() == 0);

    const auto reset = slots.plan(20, {}, true);
    slots.commit(reset);
    CHECK(reset.destination() == 0);
    try {
        slots.commit(reset);
        std::abort();
    } catch (const std::invalid_argument &) {}
    try {
        tegra::H264Slots another;
        another.commit(slots.plan(21, {20}, false));
        std::abort();
    } catch (const std::invalid_argument &) {}
    tegra::H264Slots full;
    std::vector<unsigned> retained;
    for (unsigned picture = 1; picture <= 17; ++picture) {
        const auto plan = full.plan(picture, retained, picture == 1);
        CHECK(plan.destination() == picture - 1);
        full.commit(plan);
        retained.push_back(picture);
    }
    retained.erase(retained.begin() + 4);
    const auto exchange = full.plan(18, retained, false);
    CHECK(exchange.reference_slots().back() == 16 && exchange.reference_entries().back() == 4);
    CHECK(exchange.destination() == 4);
}
