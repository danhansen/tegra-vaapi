#pragma once

#include <array>
#include <cstddef>
#include <vector>

namespace tegra {

struct Vp8Dimensions {
    unsigned width = 0, height = 0;
    unsigned horizontal_scale = 0, vertical_scale = 0;
};

struct Vp8Partition {
    std::size_t offset = 0, bytes = 0;
};

enum class Vp8Copy { keep, last, other };
enum class Vp8Reference { golden, alternate, last, current };

struct Vp8Frame {
    Vp8Dimensions dimensions;
    Vp8Partition control;
    unsigned token_count = 0;
    std::array<Vp8Partition, 8> tokens{};
    unsigned version = 0, filter_level = 0, sharpness = 0, quantizer = 0;
    bool key = false, visible = false, simple_filter = false;
    bool segmented = false, update_segment_map = false, update_segment_features = false;
    bool adjust_loop_filter = false, update_loop_filter = false;
    bool golden_sign_bias = false, alternate_sign_bias = false;
    bool refresh_entropy = false, refresh_golden = false, refresh_alternate = false, refresh_last = false;
    Vp8Copy copy_golden = Vp8Copy::keep, copy_alternate = Vp8Copy::keep;
};

// Validate the uncompressed tag, control settings through reference refresh
// and the full token partition layout. Firmware consumes the remaining
// arithmetic-coded header and macroblock data.
Vp8Frame parse_vp8_frame(const std::vector<std::byte> &packet, Vp8Dimensions previous = {});

// VA clients submit from the beginning of the Boolean control partition.
Vp8Frame parse_vp8_partitions(const std::vector<std::byte> &packet, Vp8Dimensions dimensions,
                             bool key, unsigned version, std::size_t control_bytes);

// Logical backing to retain in each GOLDEN, ALTREF and LAST slot after a
// successful decode. Copy operations can refer to another newly copied slot.
std::array<Vp8Reference, 3> next_vp8_references(const Vp8Frame &frame);

}  // namespace tegra
