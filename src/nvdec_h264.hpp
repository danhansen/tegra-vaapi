#pragma once

#include "h264_stream.hpp"
#include "vic.hpp"

namespace tegra {

// Progressive, 8-bit, 4:2:0 IDR parameters from parsed SPS/PPS. Reference
// pictures and custom scaling matrices are outside this bring-up path.
struct H264Idr {
    unsigned log2_frame_number_minus4 = 0;
    unsigned poc_type = 2;
    unsigned log2_poc_minus4 = 0;
    unsigned ref_l0_minus1 = 0;
    unsigned ref_l1_minus1 = 0;
    int initial_qp_minus26 = 0;
    int chroma_qp_offset = 0;
    int second_chroma_qp_offset = 0;
    bool cabac = false;
    bool bottom_field_order_in_frame = false;
    bool deblock_control = true;
    bool redundant_pic_count = false;
    bool transform8x8 = false;
    bool constrained_intra = false;
    bool weighted_pred = false;
    unsigned weighted_bipred = 0;
    bool direct8x8 = true;
};

struct NvdecIdrResult {
    std::shared_ptr<GemBuffer> pixels;
    BlockLinear420 layout;
    unsigned macroblocks;
};

class NvdecH264 {
public:
    explicit NvdecH264(std::shared_ptr<const DrmDevice> device);
    ~NvdecH264();
    NvdecH264(const NvdecH264 &) = delete;
    NvdecH264 &operator=(const NvdecH264 &) = delete;

    NvdecIdrResult decode_idr(const H264SliceStream &stream, const H264Idr &parameters);

private:
    struct Job;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint syncpoint_;
    std::unique_ptr<Job> pending_;
    std::mutex mutex_;
};

}  // namespace tegra
