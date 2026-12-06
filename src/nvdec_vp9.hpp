#pragma once

#include "vic.hpp"

namespace tegra {

struct Vp9Frame;

class Vp9Decoded {
public:
    const BlockLinear420 layout;
    const unsigned intra_blocks, inter_blocks;

    void detile(Vic42 &vic, const std::shared_ptr<GemBuffer> &destination, unsigned stride) const;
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
    explicit NvdecVp9(std::shared_ptr<const DrmDevice> device);
    ~NvdecVp9();

    // A packet can present zero, one, or several pictures in display order.
    std::vector<Vp9Decoded> decode(const std::vector<std::byte> &packet);
    Vp9Decoded decode_keyframe(const std::vector<std::byte> &packet);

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
