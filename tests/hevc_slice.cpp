#include "hevc_slice.hpp"

#include <cstdlib>
#include <stdexcept>

#define CHECK(expression) do { if (!(expression)) std::abort(); } while (false)

namespace {

void invalid(const std::vector<std::byte> &sample)
{
    try {
        tegra::parse_hevc_slice(sample);
        std::abort();
    } catch (const std::invalid_argument &) {}
}

}  // namespace

int main()
{
    const std::vector predictive{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{2}, std::byte{1},
        std::byte{0xd0}, std::byte{0x29}, std::byte{0xa9}, std::byte{0xf0}, std::byte{0x80},
    };
    const auto picture = tegra::parse_hevc_slice(predictive);
    CHECK(picture.type == tegra::HevcSliceType::p && !picture.idr && picture.reference);
    CHECK(picture.poc_lsb == 5 && picture.skip_bits == 23);
    CHECK(picture.short_term.size() == 3);
    CHECK(picture.short_term[0].delta_poc == -1 && !picture.short_term[0].used);
    CHECK(picture.short_term[1].delta_poc == -4 && picture.short_term[1].used);
    CHECK(picture.short_term[2].delta_poc == 1 && picture.short_term[2].used);

    auto truncated = predictive;
    truncated.pop_back();
    invalid(truncated);
    auto sps_selected = predictive;
    sps_selected[7] |= std::byte{4};
    invalid(sps_selected);
    auto embedded_nal = predictive;
    embedded_nal.insert(embedded_nal.end(), {std::byte{0}, std::byte{0}, std::byte{1}, std::byte{2}});
    invalid(embedded_nal);
    invalid({std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{2}, std::byte{1},
             std::byte{0xc0}, std::byte{0}, std::byte{0}, std::byte{2}, std::byte{0x80}});
}
