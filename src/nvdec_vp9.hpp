#pragma once

#include <array>
#include "vic.hpp"

namespace tegra {


struct Vp9Decoded {
    std::shared_ptr<GemBuffer> pixels;
    BlockLinear420 layout;
    unsigned intra_blocks;
};

// Direct key-frame decode. Build the probability table from the same packet
// used for tile data. Inter-picture references and contexts are separate.
class NvdecVp9 {
public:
    explicit NvdecVp9(std::shared_ptr<const DrmDevice> device);
    ~NvdecVp9();

    Vp9Decoded decode_keyframe(const std::vector<std::byte> &packet);

private:
    struct Workspace;
    struct Output;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    std::unique_ptr<Workspace> work_;
    std::unique_ptr<Output> pending_;
    std::mutex mutex_;
};

}  // namespace tegra
