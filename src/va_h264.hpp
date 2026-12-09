#pragma once

#include "nvdec_h264.hpp"

#include <optional>
#include <va/va.h>

namespace tegra::va {

struct H264FieldData {
    H264Picture picture;
    H264SliceStream stream;
    std::vector<VAPictureH264> references;
};

struct H264DecodeData : H264FieldData {
    unsigned max_references = 0;
    VASurfaceID field_surface = VA_INVALID_SURFACE;
    std::optional<H264FieldData> second_field;
    std::array<std::vector<VASurfaceID>, 2> mvc_slice_lists;
};

unsigned h264_fields(unsigned flags);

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
    H264Slices stream_{h264_max_access_unit_bytes, h264_max_slices};
    std::optional<VASliceParameterBufferH264> first_slice_;
    std::optional<bool> idr_;
    unsigned mvc_view_ = 0;
    std::array<std::vector<VASurfaceID>, 2> mvc_slice_lists_;
};

}  // namespace tegra::va
