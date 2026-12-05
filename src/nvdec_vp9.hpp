#pragma once

#include <array>
#include "vic.hpp"

namespace tegra {

using Vp9ProbabilityTable = std::array<std::byte, 3744>;

struct Vp9Decoded {
    std::shared_ptr<GemBuffer> pixels;
    BlockLinear420 layout;
    unsigned intra_blocks;
};

// Direct key-frame transport. The caller supplies the already packed host
// probability table. VA exposure requires native probability generation and
// the inter-picture reference and context state.
class NvdecVp9 {
public:
    explicit NvdecVp9(std::shared_ptr<const DrmDevice> device);
    ~NvdecVp9();

    Vp9Decoded decode_keyframe(const std::vector<std::byte> &packet, const Vp9ProbabilityTable &probabilities);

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
