#pragma once

#include <array>
#include <cstddef>
#include <vector>

namespace tegra {

struct Vp9Tile {
    std::size_t offset, bytes;
    unsigned width_sb, height_sb;
};

struct Vp9Segment {
    std::array<bool, 4> enabled{};
    std::array<int, 4> value{};
};

struct Vp9Keyframe {
    unsigned profile = 0, depth = 8, width = 0, height = 0;
    unsigned render_width = 0, render_height = 0, color_space = 0;
    bool full_range = false, show_frame = false, error_resilient = false;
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
};

// Parse one complete visible or hidden Profile 0/2 key frame. Preserve the
// raw tile ranges so the hardware path never consumes an unvalidated offset.
Vp9Keyframe parse_vp9_keyframe(const std::vector<std::byte> &bytes);

}  // namespace tegra
