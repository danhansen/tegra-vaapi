#pragma once

#include "h264_slots.hpp"
#include "h264_stream.hpp"
#include "vic.hpp"

namespace tegra {

inline constexpr std::size_t h264_max_access_unit_bytes = 4 * 1024 * 1024;
inline constexpr unsigned h264_max_slices = 255;
inline constexpr unsigned h264_min_width = 160, h264_min_height = 120;
inline constexpr unsigned h264_max_width = 3840, h264_max_height = 2176;
inline constexpr unsigned h264_narrow_max_width = 1920, h264_narrow_max_height = 1088;

constexpr bool h264_extent(unsigned width, unsigned height, bool progressive_avc)
{
    const auto max_width = progressive_avc ? h264_max_width : h264_narrow_max_width;
    const auto max_height = progressive_avc ? h264_max_height : h264_narrow_max_height;
    return width >= h264_min_width && width <= max_width &&
           height >= h264_min_height && height <= max_height &&
           width % 2 == 0 && height % 2 == 0;
}

constexpr unsigned h264_macroblocks(unsigned samples) { return (samples + 15) / 16; }
constexpr unsigned h264_frame_rows(unsigned height, bool frame_mbs_only)
{
    return frame_mbs_only ? h264_macroblocks(height) : ((height + 31) / 32) * 2;
}

// Frame-picture controls for 8-bit 4:2:0 H.264 from parsed SPS/PPS.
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
    bool frame_mbs_only = true;
    bool mbaff = false;
};

struct H264Reference {
    H264Slots::PictureId id;
    std::shared_ptr<GemBuffer> pixels;
    std::uint16_t frame_index;
    std::int32_t top_order, bottom_order;
    bool long_term;
    unsigned fields = 3; // Bit 0 is top, bit 1 is bottom.
    bool field_coded = false;
};

struct H264Mvc {
    unsigned view_id = 0;
    // Entry indices in refs, distinct from the reconstruction slot.
    std::array<std::vector<unsigned>, 2> inter_view;
};

struct H264Picture {
    H264Controls controls;
    H264Slots::PictureId id = 1;
    std::uint16_t frame_number = 0;
    std::int32_t top_order = 0, bottom_order = 0;
    bool idr = true, reference = true;
    unsigned field = 0; // Zero is a frame, one is top, two is bottom.
    std::vector<H264Reference> refs;
    std::optional<H264Mvc> mvc;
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

// Optional same-device detile into staging. The caller must use the
// linear output only after decode() returns with verified NVDEC status.
struct H264EarlyDetile {
    Vic42 &vic;
    std::shared_ptr<GemBuffer> destination;
    Nv12Layout layout;
    bool *pending_after_submit = nullptr;
    std::optional<VicRect> source_region;
    std::exception_ptr *failure = nullptr;
};
using H264EarlyDetileSelector = std::function<std::optional<H264EarlyDetile>()>;

class NvdecH264 {
public:
    NvdecH264(std::shared_ptr<const DrmDevice> device, unsigned max_references,
              unsigned width, unsigned height, bool frame_mbs_only = true, bool mvc = false, std::shared_ptr<CodecPlacement> placement = {});
    ~NvdecH264();
    bool requires_reset() const;
    NvdecH264(const NvdecH264 &) = delete;
    NvdecH264 &operator=(const NvdecH264 &) = delete;

    NvdecH264Result decode(const H264SliceStream &stream, const H264Picture &picture,
                           const H264SetupObserver &observer = {},
                           const H264MotionObserver &motion = {},
                           const H264EarlyDetileSelector &select_detile = {});

    NvdecH264Result decode_fields(const H264SliceStream &first_stream, const H264Picture &first,
                                  const H264SliceStream &second_stream, const H264Picture &second,
                                  const H264SetupObserver &observer = {});

private:
    void validate_picture(const H264SliceStream &stream, const H264Picture &picture, bool second_field = false) const;
    std::pair<NvdecH264Result, unsigned> submit_picture(
        const H264SliceStream &stream, const H264Picture &picture,
        const H264SetupObserver &observer, const H264MotionObserver &motion,
        std::shared_ptr<GemBuffer> paired_pixels = {}, unsigned paired_slot = H264Slots::slot_count,
        bool first_reference = false, const H264EarlyDetileSelector &select_detile = {});

    struct Job;
    struct Workspace;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    std::shared_ptr<Syncpoint> syncpoint_;
    H264Slots slots_;
    unsigned max_references_;
    const bool frame_mbs_only_, mvc_;
    std::array<std::vector<H264Slots::PictureId>, 2> mvc_live_;
    bool awaiting_dependent_view_ = false;
    unsigned dependent_view_id_ = 0;
    H264Slots::PictureId mvc_base_id_ = 0;
    BlockLinear420 layout_;
    std::uint32_t picture_index_ = 0;
    bool failed_pair_ = false;
    std::array<std::weak_ptr<GemBuffer>, H264Slots::slot_count> slot_pixels_;
    std::unique_ptr<Workspace> workspace_;
    std::unique_ptr<Job> pending_;
    mutable std::mutex mutex_;
};

}  // namespace tegra
