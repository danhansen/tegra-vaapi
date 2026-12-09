#pragma once

#include "h264_slots.hpp"
#include "hevc_slice.hpp"
#include "vic.hpp"

#include <cstdint>
#include <mutex>
#include <vector>

namespace tegra {

struct HevcScalingLists {
    std::uint8_t dc16[6], dc32[2], reserved[8]{};
    std::uint8_t matrix4[6][16], matrix8[6][64], matrix16[6][64], matrix32[2][64];
};

struct HevcSequence {
    unsigned width = 1280, height = 720, depth = 8;
    unsigned min_cb = 3, max_cb = 6, min_tb = 2, max_tb = 5;
    unsigned transform_depth_inter = 0, transform_depth_intra = 0;
    int initial_qp = 26;
    int cb_qp_offset = 0, cr_qp_offset = 0;
    int beta_offset_div2 = 0, tc_offset_div2 = 0;
    unsigned default_l0 = 1, default_l1 = 1;
    unsigned qp_delta_depth = 1, parallel_merge_log2 = 2;
    bool sao = true, temporal_mvp = true, smooth_intra = true;
    bool sign_data_hiding = true, qp_delta = true, weighted_pred = true;
    bool weighted_bipred = false, slice_chroma_qp_offsets = false;
    bool entropy_sync = true, loop_filter_across_slices = true;
    unsigned chroma_format = 1;
    bool amp = false, transform_skip = false;
    bool deblocking_control = false, deblocking_override = false;
    bool cabac_init = false, deblocking_disabled = false, list_modification = false, dependent_segments = false;
    unsigned extra_header_bits = 0, poc_bits = 8;
    bool loop_filter_across_tiles = false;
    struct Pcm {
        unsigned luma_depth, chroma_depth, min_cb, max_cb;
        bool disable_filter;
    };
    std::optional<Pcm> pcm;
    struct RangeExtension {
        bool rotate_transform_skip = false, transform_skip_context = false;
        bool implicit_rdpcm = false, explicit_rdpcm = false;
        bool disable_intra_smoothing = false, high_precision_offsets = false;
        bool persistent_rice = false, cross_component_prediction = false;
        unsigned log2_max_transform_skip = 2;
    };
    RangeExtension rext;
    using ScalingLists = HevcScalingLists;
    std::optional<ScalingLists> scaling_lists;
    HevcTileGrid tiles;
    HevcRpsSyntax rps;
};

struct HevcPicture {
    H264Slots::PictureId id = 1;
    int poc = 0;
    bool idr = true, cra = false, reference = true;
    std::vector<H264Slots::PictureId> references;
};

struct HevcDecoded {
    std::shared_ptr<GemBuffer> pixels;
    BlockLinear420 layout;
    unsigned intra_blocks, inter_blocks;
    std::optional<BlockLinear444> full_chroma;
};

class NvdecHevc {
public:
    NvdecHevc(std::shared_ptr<const DrmDevice> device, unsigned depth,
              unsigned width = 1280, unsigned height = 720, unsigned chroma_format = 1, std::shared_ptr<CodecPlacement> placement = {});
    static constexpr unsigned min_width = 136, max_width = 7680;
    static constexpr unsigned min_height = 104, max_coded_height = 4352;
    struct Extent {
        unsigned width, height;
    };
    static constexpr Extent maximum_extent(unsigned chroma_format)
    {
        if (chroma_format == 3)
            return {3840, 2176};
        return {max_width, max_coded_height};
    }
    static bool valid_extent(unsigned width, unsigned height, Extent maximum);
    ~NvdecHevc();
    bool requires_reset() const;

    HevcDecoded decode(const HevcSequence &sequence, const HevcPicture &picture,
                       const std::vector<std::byte> &annex_b);
    HevcDecoded decode_idr(const HevcSequence &sequence, const std::vector<std::byte> &annex_b);

    // Prepare a two-layer pair. The diagnostic caller can verify the base
    // before proceeding. The first pair must start at a random-access point.
    HevcDecoded decode_multiview_base(
        const std::array<HevcSequence, 2> &sequences,
        const std::array<std::vector<std::byte>, 2> &annex_b,
        const HevcLayerSyntax &enhancement, bool max_one_active_ref_layer,
        const std::array<HevcPicture, 2> &pictures = {HevcPicture{}, HevcPicture{2, 0, false, true, true, {}}});
    HevcDecoded decode_multiview_dependent();

private:
    HevcSlice prepare(const HevcSequence &sequence, const HevcPicture &picture,
                      const std::vector<std::byte> &annex_b, const HevcLayerSyntax *layer = nullptr) const;
    HevcDecoded submit(const HevcSequence &sequence, const HevcPicture &picture,
                       const std::vector<std::byte> &annex_b, const HevcSlice &slice,
                       unsigned view_setup = 0, H264Slots::PictureId base_reference = 0);

    struct Workspace;
    struct Output;
    struct InitialEnhancement;
    struct Reference {
        std::shared_ptr<GemBuffer> pixels;
        int poc = 0;
        H264Slots::PictureId id = 0;
        unsigned layer = 0;
    };
    H264Slots slots_;
    std::array<Reference, H264Slots::slot_count> references_{};
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    const unsigned depth_;
    const BlockLinear420 layout_;
    const std::optional<BlockLinear444> layout_444_;
    std::unique_ptr<Workspace> workspace_;
    std::unique_ptr<Output> pending_;
    std::unique_ptr<InitialEnhancement> initial_enhancement_;
    bool needs_reset_ = false;
    bool multiview_start_ = false;
    H264Slots::PictureId last_multiview_picture_ = 0;
    unsigned enhancement_layer_ = 0;
    mutable std::mutex mutex_;
};

}  // namespace tegra
