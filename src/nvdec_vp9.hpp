#pragma once

#include "vic.hpp"
#include "vp9_header.hpp"

#include <array>
#include <functional>

namespace tegra {

struct Vp9ForwardProbabilities;

using Vp9PictureSetup = std::array<std::byte, 256>;

unsigned vp9_xavier_pitch_samples(unsigned width, unsigned depth);
Vp9ReferenceGeometry vp9_xavier_storage(const Vp9Frame &frame, Vp9ReferenceGeometry previous);

Vp9PictureSetup vp9_xavier_picture_setup(const Vp9Frame &frame, const Vp9Frame *previous,
                                         const Vp9ForwardProbabilities &probabilities,
                                         std::size_t tile_bytes, const Vp9ReferenceMap &references,
                                         const Vp9ReferenceGeometry &storage,
                                         const std::array<unsigned, 3> &reference_pitches);

class Vp9Decoded {
public:
    const BlockLinear420 layout;
    const unsigned intra_blocks, inter_blocks;

    void blit(Vic42 &vic, Linear420View destination, Pixel420 format, std::optional<VicRect> region,
              VicTransform transform) const;
    void detile(Vic42 &vic, const std::shared_ptr<GemBuffer> &destination, Nv12Layout target,
                std::optional<VicRect> region = std::nullopt) const;
    bool poisoned() const { return pixels_->poisoned(); }
    bool shares_backing(const Vp9Decoded &other) const { return pixels_ == other.pixels_; }

private:
    friend class NvdecVp9;
    Vp9Decoded(std::shared_ptr<GemBuffer> pixels, BlockLinear420 layout, unsigned intra, unsigned inter)
        : layout(layout), intra_blocks(intra), inter_blocks(inter), pixels_(std::move(pixels)) {}

    // The application can read back snapshots. Only the decoder can access
    // the original backing, which may remain in the prediction chain.
    std::shared_ptr<GemBuffer> pixels_;
};

// Decode complete VP9 packets in bitstream order. The session owns the
// reference mapping, entropy contexts and previous-picture scratch.
class NvdecVp9 {
public:
    static constexpr unsigned min_width = 320, min_height = 240;
    static constexpr unsigned max_width = 7680, max_height = 4320;
    // Bound compressed storage and reserve one page for NVDEC read padding.
    static constexpr std::size_t max_frame_bytes = 16 * 1024 * 1024 - 4096;
    static bool supports_extent(unsigned width, unsigned height);

    explicit NvdecVp9(std::shared_ptr<const DrmDevice> device, std::shared_ptr<CodecPlacement> placement = {});
    ~NvdecVp9();

    // A packet can present zero, one, or several pictures in display order.
    std::vector<Vp9Decoded> decode(const std::vector<std::byte> &packet);
    Vp9Decoded decode_keyframe(const std::vector<std::byte> &packet);
    Vp9Decoded decode_coded(const std::vector<std::byte> &packet,
                            const std::array<const Vp9Decoded *, 3> &references,
                            const std::function<void(const Vp9Frame &)> &check_header);

private:
    struct Workspace;
    struct Output;
    struct StreamState;
    Vp9Decoded decode_picture(const std::vector<std::byte> &packet, Vp9Frame frame);
    Vp9Decoded display_reference(unsigned slot) const;

    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    std::unique_ptr<Workspace> work_;
    std::unique_ptr<StreamState> state_;
    std::shared_ptr<Output> pending_;
    std::mutex mutex_;
};

}  // namespace tegra
