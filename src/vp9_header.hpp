#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

namespace tegra {

struct Vp9PacketFrame {
    std::size_t offset, bytes;
};

std::vector<Vp9PacketFrame> split_vp9_packet(const std::vector<std::byte> &bytes);

struct Vp9Tile {
    std::size_t offset, bytes;
    unsigned width_sb, height_sb;
};

struct Vp9Segment {
    std::array<bool, 4> enabled{};
    std::array<int, 4> value{};
};

struct Vp9Frame {
    unsigned profile = 0, depth = 8, width = 0, height = 0;
    unsigned render_width = 0, render_height = 0, color_space = 0;
    bool key = true, full_range = false, show_frame = false, error_resilient = false;
    bool intra_only = false;
    std::optional<unsigned> display_reference;
    bool high_precision_mv = false;
    unsigned interpolation_filter = 0, refresh_refs = 255, reset_context = 0;
    std::array<unsigned, 3> references{};
    std::array<bool, 3> sign_bias{};
    bool refresh_context = false, frame_parallel = true;
    unsigned context = 0;
    unsigned filter_level = 0, filter_sharpness = 0;
    bool filter_deltas = false;
    std::array<int, 4> ref_filter{1, 0, -1, -1};
    std::array<int, 2> mode_filter{};
    unsigned quantizer = 0, transform_mode = 0;
    int y_dc = 0, uv_dc = 0, uv_ac = 0;
    bool segmented = false, segment_map = false, segment_temporal = false, segment_absolute = false;
    std::array<unsigned, 7> segment_tree{255, 255, 255, 255, 255, 255, 255};
    std::array<unsigned, 3> segment_pred{255, 255, 255};
    std::array<Vp9Segment, 8> segments{};
    unsigned tile_columns_log2 = 0, tile_rows_log2 = 0;
    std::size_t header_bytes = 0, compressed_bytes = 0;
    std::vector<Vp9Tile> tiles;

    bool is_intra() const { return key || intra_only; }
    bool resets_past_state() const { return is_intra() || error_resilient; }
};

struct Vp9ReferenceGeometry {
    unsigned width = 0, height = 0, profile = 0, depth = 0, color_space = 0;
    bool full_range = false;
};

using Vp9ReferenceMap = std::array<Vp9ReferenceGeometry, 8>;

// Parse a full Profile 0/2 frame against a snapshot of the committed stream
// state. A show-existing header identifies the logical slot to present.
Vp9Frame parse_vp9_frame(const std::vector<std::byte> &bytes, const Vp9ReferenceMap &references,
                        const Vp9Frame *previous = nullptr);
Vp9Frame parse_vp9_keyframe(const std::vector<std::byte> &bytes);
Vp9ReferenceGeometry vp9_reference_geometry(const Vp9Frame &frame);

// Assemble a visible, error-resilient Profile 0 keyframe from Xavier's
// single-tile payload in the measured default-probability encode mode.
std::vector<std::byte> vp9_xavier_key_frame(unsigned width, unsigned height, unsigned qindex,
                                           unsigned filter, const std::vector<std::byte> &tile, unsigned sharpness = 0);
std::vector<std::byte> vp9_xavier_inter_frame(unsigned width, unsigned height, unsigned qindex,
                                             unsigned filter, const std::vector<std::byte> &tile, unsigned sharpness = 0);

}  // namespace tegra
