#pragma once

#include "h264_packed.hpp"
#include "nvenc_rate_control.hpp"
#include "nvenc_input_pipeline.hpp"

#include <array>
#include <memory>
#include <mutex>
#include <variant>
#include <vector>

namespace tegra {

using NvencH264RateMode = NvencRateMode;
using NvencH264RateControl = NvencRateControl;

// Progressive H.264 picture parameters.
struct NvencIdrParameters {
    H264Headers headers{320, 240, 21, 8, 8, 4, 4};
    unsigned qp = 25;
    std::optional<unsigned> idr_pic_id;
    bool repair_repeated_idr_id = false;
    H264PackedHeaders packed{};
    bool emit_packed_sps = false, emit_packed_pps = false;
    std::optional<NvencH264RateControl> rate{};
    bool reset_rate = false;
    H264PackedPrefix prefix{};
    // Frame units since IDR. Set on every picture of an explicitly reordered GOP.
    std::optional<unsigned> display_order{};
    unsigned poc_step = 2;
    unsigned b_l0_references = 2;
    unsigned ip_period = 1;
};

struct NvencH264Result {
    std::vector<std::byte> packet;
    unsigned intra_macroblocks, inter_macroblocks, average_qp;
};

struct NvencH264PreparedInput {
    BlockLinear420 layout;
};

using NvencH264Source = std::variant<Nv12Layout, Linear444, BlockLinear420, NvencH264PreparedInput>;

class NvencH264 {
public:
    explicit NvencH264(std::shared_ptr<const DrmDevice> device, unsigned width = 320,
                       unsigned height = 240, bool lossless_444 = false,
                       std::optional<NvencH264RateControl> rate = std::nullopt,
                       std::shared_ptr<CodecPlacement> placement = {});
    ~NvencH264();

    static constexpr unsigned min_width = 320, min_height = 240;
    static constexpr unsigned narrow_max_width = 1920, narrow_max_height = 1080;
    static constexpr unsigned max_width = 3840, max_height = 2160;
    static constexpr unsigned max_coded_height = (max_height + 15U) & ~15U;
    // Keep frame_num and doubled type-0 POC within their qualified 8-bit fields.
    static constexpr unsigned max_ip_frames = 128;
    static bool valid_extent(unsigned width, unsigned height);
    static bool can_stage_cropped_nv12(const BlockLinear420 &source, const BlockLinear420 &visible);
    static bool can_retile_nv12(const BlockLinear420 &source, const BlockLinear420 &visible);
    static BlockLinear420 input_layout(unsigned width = 320, unsigned height = 240);
    static std::shared_ptr<GemBuffer> allocate_prepared_input(const std::shared_ptr<const DrmDevice> &device,
                                                              const BlockLinear420 &layout);
    static BlockLinear444 lossless_layout(unsigned width, unsigned height);
    static std::size_t reconstruction_size(const BlockLinear420 &layout);
    static std::size_t reconstruction_size(const BlockLinear444 &layout);
    NvencH264Result encode_idr(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                      NvencH264Source source_layout,
                                      const NvencIdrParameters &parameters = {},
                                      std::shared_ptr<GemBuffer> reconstruction = {});
    NvencH264Result encode_p(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                    NvencH264Source source_layout,
                                    const NvencIdrParameters &parameters,
                                    std::shared_ptr<GemBuffer> reconstruction, const NvencInputPipeline *pipeline = nullptr);

    NvencH264Result encode_b(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                            NvencH264Source source_layout, const NvencIdrParameters &parameters,
                            std::shared_ptr<GemBuffer> reconstruction);

private:
    enum class PictureType : unsigned { p = 0, b = 1, idr = 3 };
    NvencH264Result encode(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                  NvencH264Source source_layout, const NvencIdrParameters &parameters,
                                  std::shared_ptr<GemBuffer> reconstruction, PictureType type, const NvencInputPipeline *pipeline = nullptr);
    struct Workspace;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    const BlockLinear420 layout_;
    const std::optional<BlockLinear444> layout_444_;
    const std::optional<NvencH264RateControl> rate_;
    std::unique_ptr<Workspace> workspace_;
    std::unique_ptr<ChannelMapping> pending_input_, pending_reconstruction_;
    std::array<std::unique_ptr<ChannelMapping>, 2> pending_references_;
    std::mutex mutex_;
    unsigned index_ = 0;
    std::optional<unsigned> last_idr_;
    struct ReferencePicture {
        std::shared_ptr<GemBuffer> backing;
        unsigned colocated_slot;
        std::int16_t poc_in_frames;
    };
    std::optional<ReferencePicture> anchor_, previous_anchor_;
    unsigned next_me_slot_ = 1;
    unsigned last_b_poc_ = 0;
    unsigned active_poc_step_ = 2;
    unsigned active_ip_period_ = 1;
    bool reordered_ = false;
    unsigned gop_frame_ = 0;
    std::optional<NvencH264RateControl> active_rate_;
    std::vector<std::byte> active_headers_;
    bool ip_sequence_ = false;
};

}  // namespace tegra
