#pragma once

#include "nvdec_h264.hpp"

#include <optional>
#include <va/va.h>

namespace tegra::va {

struct H264DecodeData {
    H264Picture picture;
    H264SliceStream stream;
    std::vector<VAPictureH264> references;
    unsigned max_references = 0;
};

class H264Input {
public:
    explicit H264Input(VAProfile profile) : profile_(profile) {}
    VAStatus append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes);
    std::vector<VAPictureH264> references() const;
    H264DecodeData finish(VASurfaceID target, Nv12Layout layout) const;

private:
    VAProfile profile_;
    std::optional<VAPictureParameterBufferH264> parameters_;
    std::optional<VAIQMatrixBufferH264> weights_;
    std::vector<VASliceParameterBufferH264> slices_;
    H264Slices stream_{4 * 1024 * 1024, 255};
    std::optional<VASliceParameterBufferH264> first_slice_;
    std::optional<bool> idr_;
};

}  // namespace tegra::va
