#pragma once

#include "vic.hpp"

#include <mutex>
#include <vector>

namespace tegra {

struct HevcIdr {
    unsigned width = 1280, height = 720, depth = 8;
    unsigned min_cb = 3, max_cb = 6, min_tb = 2, max_tb = 5;
    unsigned transform_depth_inter = 0, transform_depth_intra = 0;
    int initial_qp = 26;
    unsigned default_l0 = 1, default_l1 = 1;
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

class NvdecHevc {
public:
    NvdecHevc(std::shared_ptr<const DrmDevice> device, unsigned depth);
    ~NvdecHevc();

    HevcDecodedIdr decode_idr(const HevcIdr &picture, const std::vector<std::byte> &annex_b);

private:
    struct Workspace;
    struct Output;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    const unsigned depth_;
    const BlockLinear420 layout_;
    std::unique_ptr<Workspace> workspace_;
    std::unique_ptr<Output> pending_;
    std::mutex mutex_;
};

}  // namespace tegra
