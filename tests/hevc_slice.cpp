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

    const std::vector extended{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{2}, std::byte{1},
        std::byte{0xe4}, std::byte{0x0a}, std::byte{0x6a}, std::byte{0x7c}, std::byte{0x20}, std::byte{0},
    };
    const auto extra = tegra::parse_hevc_slice(extended, {}, 0, 2);
    CHECK(extra.type == picture.type && extra.poc_lsb == picture.poc_lsb &&
          extra.skip_bits == picture.skip_bits && extra.short_term.size() == picture.short_term.size());
    for (std::size_t i = 0; i < extra.short_term.size(); ++i) {
        CHECK(extra.short_term[i].delta_poc == picture.short_term[i].delta_poc);
        CHECK(extra.short_term[i].used == picture.short_term[i].used);
    }
    try {
        tegra::parse_hevc_slice(extended, {}, 0, 8);
        std::abort();
    } catch (const std::invalid_argument &) {}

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

    using std::byte;
    const std::vector first_idr{byte{0}, byte{0}, byte{0}, byte{1}, byte{0x28}, byte{1},
                                byte{0xac}, byte{0x80}};
    const std::vector second_idr{byte{0}, byte{0}, byte{0}, byte{1}, byte{0x28}, byte{1},
                                 byte{0x2b}, byte{0x80}};
    auto access_unit = first_idr;
    access_unit.insert(access_unit.end(), second_idr.begin(), second_idr.end());
    const auto slices = tegra::parse_hevc_access_unit(access_unit, 4, {}, 0, 0);
    CHECK(slices.size() == 2 && slices.front().idr && slices.back().idr &&
          slices.front().segment_address == 0 && slices.back().segment_address == 1);
    const auto reject_access_unit = [](const auto &unit) {
        try {
            tegra::parse_hevc_access_unit(unit, 4, {}, 0, 0);
            std::abort();
        } catch (const std::invalid_argument &) {}
    };
    auto mismatched_nal = access_unit;
    mismatched_nal[first_idr.size() + 4] = byte{0x26};
    reject_access_unit(mismatched_nal);
    reject_access_unit(second_idr);
    access_unit.insert(access_unit.end(), second_idr.begin(), second_idr.end());
    reject_access_unit(access_unit);

    const std::vector cra{byte{0}, byte{0}, byte{0}, byte{1}, byte{0x2a}, byte{1},
                          byte{0xac}, byte{0x30}, byte{0x5b}, byte{0x49}, byte{0x41}, byte{0x98}};
    const auto clean = tegra::parse_hevc_slice(cra);
    CHECK(clean.cra && !clean.idr && clean.reference && clean.poc_lsb == 12 &&
          clean.skip_bits == 27 && clean.short_term.size() == 4);
    for (const auto &reference : clean.short_term)
        CHECK(!reference.used);
    const std::vector rasl{byte{0}, byte{0}, byte{0}, byte{1}, byte{0x12}, byte{1},
                           byte{0xe1}, byte{0x62}, byte{0x25}, byte{0xdf}, byte{0xdc}, byte{0x60}};
    const auto leading = tegra::parse_hevc_slice(rasl);
    CHECK(!leading.cra && !leading.idr && leading.reference && leading.type == tegra::HevcSliceType::b);

    const tegra::HevcTileGrid tiles{{2, 2}, {2}};
    const auto tile_scan = tiles.scan_order(4, 2);
    CHECK(tile_scan == std::vector<unsigned>({0, 1, 4, 5, 2, 3, 6, 7}));
    try {
        tiles.scan_order(4, 3);
        std::abort();
    } catch (const std::invalid_argument &) {}
    // These independent IDR segments start at raster addresses 0, 4
    // and 2. The tile-scan addresses still increase.
    std::vector tiled_picture = first_idr;
    const std::vector tile_left{byte{0}, byte{0}, byte{0}, byte{1}, byte{0x28}, byte{1},
                                byte{0x31}, byte{0x80}, byte{0x80}};
    const std::vector tile_right{byte{0}, byte{0}, byte{0}, byte{1}, byte{0x28}, byte{1},
                                 byte{0x29}, byte{0x80}, byte{0x80}};
    tiled_picture.insert(tiled_picture.end(), tile_left.begin(), tile_left.end());
    tiled_picture.insert(tiled_picture.end(), tile_right.begin(), tile_right.end());
    const auto tiled_slices = tegra::parse_hevc_access_unit(tiled_picture, 8, {}, 0, 0, 8, tile_scan);
    CHECK(tiled_slices.size() == 3 && tiled_slices[1].segment_address == 4 &&
          tiled_slices[2].segment_address == 2);
    const std::vector short_poc{byte{0}, byte{0}, byte{0}, byte{1}, byte{2}, byte{1},
                                byte{0xe2}, byte{0x5f}, byte{0xe8}, byte{0x67}};
    const auto short_slices = tegra::parse_hevc_access_unit(short_poc, 104, {}, 0, 0, 4);
    CHECK(short_slices.size() == 1 && short_slices[0].poc_lsb == 1);

    auto dependent_picture = first_idr;
    const std::vector continuation{byte{0}, byte{0}, byte{0}, byte{1}, byte{0x28}, byte{1},
                                    byte{0x36}, byte{0x80}};
    dependent_picture.insert(dependent_picture.end(), continuation.begin(), continuation.end());
    const auto segments = tegra::parse_hevc_access_unit(dependent_picture, 4, {}, 0, 0, 8, {}, true);
    CHECK(segments.size() == 2 && !segments[0].dependent && segments[1].dependent &&
          segments[1].segment_address == 1 && segments[1].type == segments[0].type);
    const auto reject_dependent = [](const auto &unit) {
        try {
            tegra::parse_hevc_access_unit(unit, 4, {}, 0, 0, 8, {}, true);
            std::abort();
        } catch (const std::invalid_argument &) {}
    };
    reject_dependent(continuation);
    dependent_picture[first_idr.size() + 4] = byte{0x26};
    reject_dependent(dependent_picture);
}
