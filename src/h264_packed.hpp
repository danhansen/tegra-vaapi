#pragma once

#include "h264_headers.hpp"

namespace tegra {

struct H264PackedHeaders {
    std::vector<std::byte> sps, pps;
};

struct H264PackedPrefix {
    std::vector<std::byte> aud, sei;
};

// Parse bounded parameter-set NAL units and normalize their Annex B prefixes.
H264PackedHeaders split_h264_packed_headers(const std::vector<std::byte> &bytes, bool escaped);
H264PackedPrefix split_h264_packed_prefix(const std::vector<std::byte> &bytes, bool escaped);

// Validate caller headers against the firmware configuration. Generate any
// parameter set the caller did not supply.
std::vector<std::byte> h264_headers(const H264Headers &headers, const H264PackedHeaders &packed);

}  // namespace tegra
