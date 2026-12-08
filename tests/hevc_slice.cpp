#include "hevc_slice.hpp"
#include "rbsp.hpp"

#include <cstdlib>
#include <stdexcept>

#define CHECK(expression) do { if (!(expression)) std::abort(); } while (false)

namespace {

void invalid(const std::vector<std::byte> &sample, const tegra::HevcRpsSyntax &rps = {})
{
    try {
        tegra::parse_hevc_slice(sample, rps);
        std::abort();
    } catch (const std::invalid_argument &) {}
}

std::vector<std::byte> enhancement_irap(bool idr, bool implicit_ref, bool enabled, bool poc_present)
{
    tegra::Rbsp body;
    body.bit(true); // First segment.
    body.bit(false);
    body.ue(1); // PPS 1.
    body.ue(1); // P slice.
    if (poc_present)
        body.bits(0, 11);
    if (!idr) {
        body.bit(false); // Inline short-term RPS.
        body.ue(0);
        body.ue(0);
        body.bit(false); // Temporal MVP.
    }
    if (!implicit_ref)
        body.bit(enabled);
    body.bits(0, 2); // SAO flags.
    body.bit(true); // Override the default two L0 entries.
    body.ue(0);
    std::vector<std::byte> bytes;
    body.finish(bytes, {idr ? 40U : 42U, 9});
    bytes.push_back(std::byte{0x80});
    return bytes;
}

void check_multiview()
{
    const tegra::HevcListSyntax lists{{2, 1}, true, true};
    const tegra::HevcLayerSyntax implicit{1, 1, true, false, false};
    const tegra::HevcLayerSyntax explicit_idr{1, 1, false, true, false};
    const auto cra = enhancement_irap(false, true, true, true);
    invalid(cra); // Default callers still require a base layer.
    const auto decoded = tegra::parse_hevc_access_unit(cra, 1600, {}, 0, 11, {}, false, &lists, &implicit);
    CHECK(decoded.size() == 1 && decoded[0].cra && decoded[0].type == tegra::HevcSliceType::p &&
          decoded[0].inter_layer_prediction && decoded[0].poc_lsb == 0 && decoded[0].skip_bits == 14 &&
          decoded[0].active[0] == 1 && decoded[0].short_term.empty() && decoded[0].list_entries[0].empty());

    const auto idr = enhancement_irap(true, false, true, false);
    const auto started = tegra::parse_hevc_access_unit(idr, 1600, {}, 0, 11, {}, false, &lists, &explicit_idr);
    CHECK(started.size() == 1 && started[0].idr && started[0].inter_layer_prediction &&
          started[0].skip_bits == 0 && started[0].active[0] == 1);
    try {
        const auto disabled = enhancement_irap(true, false, false, false);
        tegra::parse_hevc_access_unit(disabled, 1600, {}, 0, 11, {}, false, &lists, &explicit_idr);
        std::abort();
    } catch (const std::invalid_argument &) {}

    tegra::Rbsp predicted;
    predicted.bit(true); // First segment.
    predicted.ue(1); // PPS 1.
    predicted.ue(1); // P slice.
    predicted.bits(1, 11); // POC 1.
    predicted.bit(false); // Inline short-term RPS.
    predicted.ue(1);
    predicted.ue(0);
    predicted.ue(0); // One negative reference one POC earlier.
    predicted.bit(true);
    predicted.bit(false); // Temporal MVP.
    predicted.bits(0, 2); // SAO flags.
    predicted.bit(true);
    predicted.ue(0); // One active L0 entry.
    predicted.bit(true); // Modify L0.
    predicted.bit(true); // Entry 1 requires two candidates.
    std::vector<std::byte> ordered;
    predicted.finish(ordered, {2, 9});
    ordered.push_back(std::byte{0x80});
    const auto resolved = tegra::parse_hevc_access_unit(ordered, 1600, {}, 0, 11, {}, false, &lists, &implicit);
    CHECK(resolved.size() == 1 && resolved[0].inter_layer_prediction && resolved[0].short_term.size() == 1 &&
          resolved[0].active[0] == 1 && resolved[0].list_entries[0] == std::vector<unsigned>{1});
}

}  // namespace

int main()
{
    check_multiview();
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
    const auto extra = tegra::parse_hevc_slice(extended, {}, 2);
    CHECK(extra.type == picture.type && extra.poc_lsb == picture.poc_lsb &&
          extra.skip_bits == picture.skip_bits && extra.short_term.size() == picture.short_term.size());
    for (std::size_t i = 0; i < extra.short_term.size(); ++i) {
        CHECK(extra.short_term[i].delta_poc == picture.short_term[i].delta_poc);
        CHECK(extra.short_term[i].used == picture.short_term[i].used);
    }
    try {
        tegra::parse_hevc_slice(extended, {}, 8);
        std::abort();
    } catch (const std::invalid_argument &) {}

    auto truncated = predictive;
    truncated.pop_back();
    invalid(truncated);
    auto sps_selected = predictive;
    sps_selected[7] |= std::byte{4};
    invalid(sps_selected);
    const tegra::HevcRpsSyntax sps{3, {{-4, true}, {1, true}}, 0};
    sps_selected[7] = std::byte{0x2e}; // SPS flag and two-bit index 2.
    const auto selected = tegra::parse_hevc_slice(sps_selected, sps);
    CHECK(selected.sps_rps_index == 2 && selected.skip_bits == 11 &&
          selected.short_term.size() == 2 && selected.short_term[0].delta_poc == -4);
    sps_selected[7] = std::byte{0x2f};
    invalid(sps_selected, sps);

    const std::vector predicted{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{2}, std::byte{1},
        std::byte{0xd0}, std::byte{0x2b}, std::byte{0x68}, std::byte{0x80},
    };
    auto inline_rps = sps;
    inline_rps.inline_bits = 7;
    const auto derived = tegra::parse_hevc_slice(predicted, inline_rps);
    CHECK(!derived.sps_rps_index && derived.skip_bits == 16 && derived.short_term.size() == 2);
    inline_rps.inline_bits = 6; // Stops before the required use-delta flag.
    invalid(predicted, inline_rps);

    const std::vector wrapped_long_term{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{2}, std::byte{1},
        std::byte{0xd0}, std::byte{0x29}, std::byte{0xa9}, std::byte{0xf5},
        std::byte{0xf5}, std::byte{0xa0}, std::byte{0x80},
    };
    tegra::HevcRpsSyntax long_term;
    long_term.long_term_sps_count = 0;
    long_term.current_poc = 261;
    long_term.long_term_dpb = {{250, true}};
    const auto wrapped = tegra::parse_hevc_slice(wrapped_long_term, long_term);
    CHECK(wrapped.skip_bits == 39 && wrapped.long_term.size() == 1 &&
          wrapped.long_term.front().poc == 250 && wrapped.long_term.front().used);
    long_term.long_term_dpb.front().poc += 256; // Same LSB, wrong MSB cycle.
    invalid(wrapped_long_term, long_term);

    // Two SPS entries with different explicit MSB cycles, followed by
    // an inline entry. The VA DPB deliberately lists the SPS entries
    // in the opposite order.
    const std::vector mixed_long_term{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{2}, std::byte{1},
        std::byte{0xd0}, std::byte{0x2b}, std::byte{0x69}, std::byte{0x5a}, std::byte{0x01}, std::byte{0xa0}, std::byte{0x80},
    };
    tegra::HevcRpsSyntax multiple_sps;
    multiple_sps.long_term_sps_count = 2;
    multiple_sps.current_poc = 517;
    multiple_sps.long_term_dpb = {{17, true}, {513, true}, {261, true}};
    multiple_sps.active_sps_long_term_order = {261, std::nullopt};
    const auto ordered = tegra::parse_hevc_slice(mixed_long_term, multiple_sps);
    CHECK(ordered.active_sps_long_term == 2 && ordered.long_term.size() == 3 &&
          ordered.long_term[0].poc == 261 && ordered.long_term[1].poc == 17 && ordered.long_term[2].poc == 513);
    multiple_sps.active_sps_long_term_order = {17, std::nullopt};
    invalid(mixed_long_term, multiple_sps);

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
    const auto slices = tegra::parse_hevc_access_unit(access_unit, 4, {}, 0);
    CHECK(slices.size() == 2 && slices.front().idr && slices.back().idr &&
          slices.front().segment_address == 0 && slices.back().segment_address == 1);
    const auto reject_access_unit = [](const auto &unit) {
        try {
            tegra::parse_hevc_access_unit(unit, 4, {}, 0);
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
    const auto tiled_slices = tegra::parse_hevc_access_unit(tiled_picture, 8, {}, 0, 8, tile_scan);
    CHECK(tiled_slices.size() == 3 && tiled_slices[1].segment_address == 4 &&
          tiled_slices[2].segment_address == 2);
    const std::vector short_poc{byte{0}, byte{0}, byte{0}, byte{1}, byte{2}, byte{1},
                                byte{0xe2}, byte{0x5f}, byte{0xe8}, byte{0x67}};
    const auto short_slices = tegra::parse_hevc_access_unit(short_poc, 104, {}, 0, 4);
    CHECK(short_slices.size() == 1 && short_slices[0].poc_lsb == 1);

    auto dependent_picture = first_idr;
    const std::vector continuation{byte{0}, byte{0}, byte{0}, byte{1}, byte{0x28}, byte{1},
                                    byte{0x36}, byte{0x80}};
    dependent_picture.insert(dependent_picture.end(), continuation.begin(), continuation.end());
    const auto segments = tegra::parse_hevc_access_unit(dependent_picture, 4, {}, 0, 8, {}, true);
    CHECK(segments.size() == 2 && !segments[0].dependent && segments[1].dependent &&
          segments[1].segment_address == 1 && segments[1].type == segments[0].type);
    const auto reject_dependent = [](const auto &unit) {
        try {
            tegra::parse_hevc_access_unit(unit, 4, {}, 0, 8, {}, true);
            std::abort();
        } catch (const std::invalid_argument &) {}
    };
    reject_dependent(continuation);
    dependent_picture[first_idr.size() + 4] = byte{0x26};
    reject_dependent(dependent_picture);
}
