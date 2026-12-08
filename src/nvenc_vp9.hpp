#pragma once

#include "nvenc_input_pipeline.hpp"

#include <array>
#include <mutex>
#include <vector>

namespace tegra {

using NvencVp9Setup = std::array<std::byte, 4096>;

// Build the encoder setup for a visible NV12 Profile 0 key picture.
NvencVp9Setup nvenc_vp9_key_setup(unsigned width, unsigned height, unsigned qindex = 80);

struct NvencVp9Picture {
    std::vector<std::byte> packet;
    std::shared_ptr<GemBuffer> luma, chroma;
    BlockLinear420 layout;
};

class NvencVp9 {
public:
    explicit NvencVp9(std::shared_ptr<const DrmDevice> device, std::shared_ptr<CodecPlacement> placement = {});
    ~NvencVp9();

    static constexpr unsigned min_width = 320, min_height = 240;
    static constexpr unsigned max_width = 3840, max_height = 2160, max_coded_height = 2176;
    static bool supports_extent(unsigned width, unsigned height);

    NvencVp9Picture encode_keyframe(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                    Nv12Layout source_layout, unsigned filter = 7, unsigned qindex = 80, unsigned sharpness = 0);
    NvencVp9Picture encode_inter(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                 Nv12Layout source_layout, unsigned filter = 11, unsigned qindex = 80, unsigned sharpness = 0, const NvencInputPipeline *pipeline = nullptr);

private:
    NvencVp9Picture encode(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                           Nv12Layout source_layout, unsigned filter, unsigned qindex, unsigned sharpness, bool key, const NvencInputPipeline *pipeline = nullptr);
    struct Workspace;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<CodecPlacement> placement_;
    std::unique_ptr<Workspace> work_;
    std::mutex mutex_;
};

}  // namespace tegra
