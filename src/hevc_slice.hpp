#pragma once

#include <cstddef>
#include <vector>

namespace tegra {

enum class HevcSliceType { b, p, i };

struct HevcShortRef {
    int delta_poc;
    bool used;
};

struct HevcSlice {
    HevcSliceType type;
    bool idr, cra, reference, dependent;
    unsigned poc_lsb, skip_bits, segment_address, nal_type;
    std::vector<HevcShortRef> short_term;
};

constexpr std::size_t hevc_max_access_unit_bytes = 1572864 - 4096;

struct HevcTileGrid {
    std::vector<unsigned> widths, heights; // In CTBs, including the final tile.
    std::vector<unsigned> scan_order(unsigned columns, unsigned rows) const;
};

// For base-layer slices, PPS 0, and at most one SPS short-term set.
// Keep Annex B input escaped; only the parser consumes RBSP bytes.
HevcSlice parse_hevc_slice(const std::vector<std::byte> &annex_b,
                          const std::vector<HevcShortRef> &sps_refs = {}, unsigned sps_count = 0,
                          unsigned extra_header_bits = 0);

std::vector<HevcSlice> parse_hevc_access_unit(const std::vector<std::byte> &annex_b, unsigned ctb_count,
                                            const std::vector<HevcShortRef> &sps_refs, unsigned sps_count,
                                            unsigned extra_header_bits, unsigned poc_bits = 8,
                                            const std::vector<unsigned> &tile_scan = {},
                                            bool dependent_segments = false);

}  // namespace tegra
