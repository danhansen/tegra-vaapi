#pragma once

#include "vic.hpp"

#include <vector>

namespace tegra {

struct HevcIdr {
    unsigned width = 1280, height = 720, depth = 8;
    unsigned min_cb = 3, max_cb = 6, min_tb = 2, max_tb = 5;
    unsigned transform_depth_inter = 0, transform_depth_intra = 0;
    unsigned initial_qp = 26, default_l0 = 1, default_l1 = 1;
    unsigned qp_delta_depth = 1, parallel_merge_log2 = 2;
    bool sao = true, temporal_mvp = true, smooth_intra = true;
    bool sign_data_hiding = true, qp_delta = true, weighted_pred = true;
    bool entropy_sync = true, loop_filter_across_slices = true;
};

struct HevcDecodedIdr {
    std::shared_ptr<GemBuffer> pixels;
    BlockLinear420 layout;
    unsigned intra_blocks;
};

HevcDecodedIdr decode_hevc_idr(std::shared_ptr<const DrmDevice> device,
                                    const HevcIdr &picture, const std::vector<std::byte> &annex_b);

}  // namespace tegra
