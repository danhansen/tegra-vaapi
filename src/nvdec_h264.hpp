#pragma once

#include "h264_slots.hpp"
#include "h264_stream.hpp"
#include "vic.hpp"

namespace tegra {

// Progressive, 8-bit, 4:2:0 picture controls from parsed SPS/PPS.
struct H264Controls {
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

struct H264Reference {
    H264Slots::PictureId id;
    std::shared_ptr<GemBuffer> pixels;
    std::uint16_t frame_index;
    std::int32_t top_order, bottom_order;
    bool long_term;
};

struct H264Picture {
    H264Controls controls;
    H264Slots::PictureId id = 1;
    std::uint16_t frame_number = 0;
    std::int32_t top_order = 0, bottom_order = 0;
    bool idr = true, reference = true;
    std::vector<H264Reference> refs;
    // From the codec's scaling lists, in the firmware's raster order.
    std::array<std::uint8_t, 224> scaling = [] {
        std::array<std::uint8_t, 224> flat{};
        flat.fill(16);
        return flat;
    }();
};

struct NvdecH264Result {
    std::shared_ptr<GemBuffer> pixels;
    BlockLinear420 layout;
    unsigned macroblocks;
};

using H264Setup = std::array<std::byte, 1024>;
using H264SetupObserver = std::function<void(const H264Setup &)>;
using H264MotionObserver = std::function<void(const std::byte *, std::size_t)>;

class NvdecH264 {
public:
    explicit NvdecH264(std::shared_ptr<const DrmDevice> device, unsigned max_references = 16);
    ~NvdecH264();
    NvdecH264(const NvdecH264 &) = delete;
    NvdecH264 &operator=(const NvdecH264 &) = delete;

    NvdecH264Result decode(const H264SliceStream &stream, const H264Picture &picture,
                           const H264SetupObserver &observer = {},
                           const H264MotionObserver &motion = {});

private:
    struct Job;
    struct Workspace;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint syncpoint_;
    H264Slots slots_;
    unsigned max_references_;
    std::uint32_t picture_index_ = 0;
    std::array<std::weak_ptr<GemBuffer>, H264Slots::slot_count> slot_pixels_;
    std::unique_ptr<Workspace> workspace_;
    std::unique_ptr<Job> pending_;
    std::mutex mutex_;
};

}  // namespace tegra
