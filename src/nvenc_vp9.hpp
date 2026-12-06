#pragma once

#include "vic.hpp"

#include <array>
#include <vector>

namespace tegra {

using NvencVp9Setup = std::array<std::byte, 4096>;

// The first verified mode uses NV12 and one visible Profile 0 keyframe.
NvencVp9Setup nvenc_vp9_key_setup(unsigned width, unsigned height);

struct NvencVp9Keyframe {
    std::vector<std::byte> packet;
    std::shared_ptr<GemBuffer> luma, chroma;
    BlockLinear420 layout;
};

class NvencVp9 {
public:
    explicit NvencVp9(std::shared_ptr<const DrmDevice> device) : device_(std::move(device)) {}

    NvencVp9Keyframe encode_keyframe(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                    Nv12Layout source_layout);

private:
    std::shared_ptr<const DrmDevice> device_;
};

}  // namespace tegra
