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
    bool idr, reference;
    unsigned poc_lsb, skip_bits;
    std::vector<HevcShortRef> short_term;
};

// For one base-layer slice, PPS 0, and at most one SPS short-term set.
// Keep Annex B input escaped; only the parser consumes RBSP bytes.
HevcSlice parse_hevc_slice(const std::vector<std::byte> &annex_b,
                          const std::vector<HevcShortRef> &sps_refs = {}, unsigned sps_count = 0,
                          unsigned extra_header_bits = 0);

}  // namespace tegra
