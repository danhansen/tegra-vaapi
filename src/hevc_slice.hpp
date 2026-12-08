#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

namespace tegra {

enum class HevcSliceType { b, p, i };

struct HevcShortRef {
    int delta_poc;
    bool used;
};

struct HevcLongRef {
    int poc;
    bool used;
};

struct HevcRpsSyntax {
    unsigned sps_count = 0;
    std::vector<HevcShortRef> resolved;
    std::optional<unsigned> inline_bits;
    std::optional<unsigned> long_term_sps_count{};
    int current_poc = 0;
    std::vector<HevcLongRef> long_term_dpb{};
    // Active SPS-selected POC order resolved from the client's effective slice lists.
    std::vector<std::optional<int>> active_sps_long_term_order{};
};

struct HevcListSyntax {
    std::array<unsigned, 2> default_active;
    bool temporal_mvp, sao;
    bool list_modification = true;
};

// A two-layer stream with one direct reference layer for the enhancement layer.
struct HevcLayerSyntax {
    unsigned layer_id, pps_id;
    bool default_ref_layers_active;
    bool poc_lsb_absent, output_flag_present;
};

struct HevcSlice {
    HevcSliceType type;
    bool idr, cra, reference, dependent;
    unsigned poc_lsb, skip_bits, segment_address, nal_type;
    std::vector<HevcShortRef> short_term;
    std::array<unsigned, 2> active{};
    std::array<std::vector<unsigned>, 2> list_entries{};
    std::optional<unsigned> sps_rps_index;
    std::vector<HevcLongRef> long_term{};
    unsigned active_sps_long_term = 0;
    bool inter_layer_prediction = false;
};

// Bound per-picture bitstream storage, leaving one page for NVDEC read padding.
constexpr std::size_t hevc_max_access_unit_bytes = 16 * 1024 * 1024 - 4096;

// Validated single-layer Main or Main10 parameter sets for the no-delta CQP path.
struct HevcCqpClientHeaders {
    std::vector<std::byte> annex_b;
    unsigned width = 0, height = 0, visible_width = 0, visible_height = 0;
    unsigned depth = 0, level = 0, poc_bits = 0;
    int initial_qp = 0;
};

class HevcPackedPrefix;
HevcCqpClientHeaders parse_hevc_cqp_client_headers(const std::vector<std::byte> &annex_b,
                                                   HevcPackedPrefix *prefix = nullptr);

// Translate one native no-delta CQP slice for compatible client parameter
// sets with an inline one-predecessor RPS. Preserve the escaped CABAC bytes.
void append_translated_hevc_cqp_slice(std::vector<std::byte> &output, const std::byte *begin, std::size_t size,
                                      unsigned client_poc_bits, int client_initial_qp);

struct HevcTileGrid {
    std::vector<unsigned> widths, heights; // In CTBs, including the final tile.
    std::vector<unsigned> scan_order(unsigned columns, unsigned rows) const;
};

// For base-layer slices using PPS 0.
// Keep Annex B input escaped; only the parser consumes RBSP bytes.
HevcSlice parse_hevc_slice(const std::vector<std::byte> &annex_b,
                          const HevcRpsSyntax &rps = {},
                          unsigned extra_header_bits = 0);

std::vector<HevcSlice> parse_hevc_access_unit(const std::vector<std::byte> &annex_b, unsigned ctb_count,
                                            const HevcRpsSyntax &rps,
                                            unsigned extra_header_bits, unsigned poc_bits = 8,
                                            const std::vector<unsigned> &tile_scan = {},
                                            bool dependent_segments = false,
                                            const HevcListSyntax *list_syntax = nullptr,
                                            const HevcLayerSyntax *layer = nullptr);

}  // namespace tegra
