#pragma once

#include "vic.hpp"
#include "vp8_header.hpp"

namespace tegra {

class Vp8Decoded {
public:
    const BlockLinear420 layout;
    const bool visible;

    void detile(Vic42 &vic, const std::shared_ptr<GemBuffer> &destination, Nv12Layout target) const;
    bool poisoned() const { return pixels_->poisoned(); }

private:
    friend class NvdecVp8;
    Vp8Decoded(std::shared_ptr<GemBuffer> pixels, BlockLinear420 layout, bool visible)
        : layout(layout), visible(visible), pixels_(std::move(pixels)) {}

    std::shared_ptr<GemBuffer> pixels_;
};

// Direct VP8 transport for isolated qualification of the measured input fixtures.
class NvdecVp8 {
public:
    explicit NvdecVp8(std::shared_ptr<const DrmDevice> device);
    ~NvdecVp8();

    Vp8Decoded decode(const std::vector<std::byte> &packet);

private:
    struct Workspace;
    struct Output;

    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    std::unique_ptr<Workspace> work_;
    Vp8Dimensions dimensions_;
    std::array<std::shared_ptr<Output>, 3> references_{};
    std::shared_ptr<Output> pending_;
    std::uint32_t picture_index_ = 0;
    std::mutex mutex_;
};

}  // namespace tegra
