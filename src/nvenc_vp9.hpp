#pragma once

#include "vic.hpp"

#include <array>
#include <mutex>
#include <vector>

namespace tegra {

using NvencVp9Setup = std::array<std::byte, 4096>;

// The first verified mode uses NV12 and one visible Profile 0 keyframe.
NvencVp9Setup nvenc_vp9_key_setup(unsigned width, unsigned height);

struct NvencVp9Picture {
    std::vector<std::byte> packet;
    std::shared_ptr<GemBuffer> luma, chroma;
    BlockLinear420 layout;
};

class NvencVp9 {
public:
    explicit NvencVp9(std::shared_ptr<const DrmDevice> device);
    ~NvencVp9();

    NvencVp9Picture encode_keyframe(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                    Nv12Layout source_layout);
    NvencVp9Picture encode_inter(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                 Nv12Layout source_layout);

private:
    NvencVp9Picture encode(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                           Nv12Layout source_layout, bool key);
    struct Workspace;
    std::shared_ptr<const DrmDevice> device_;
    std::unique_ptr<Workspace> work_;
    std::mutex mutex_;
};

}  // namespace tegra
