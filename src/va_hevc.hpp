#pragma once

#include "nvdec_hevc.hpp"

#include <va/va.h>
#include <va/va_dec_hevc.h>

namespace tegra::va {

HevcSequence hevc_sequence(const VAPictureParameterBufferHEVC &picture,
                           const VAIQMatrixBufferHEVC *scaling_lists,
                           const VAPictureParameterBufferHEVCRext *range_extension = nullptr);

struct HevcDecodeData {
    HevcSequence sequence;
    HevcPicture picture;
    std::vector<std::byte> stream;
    struct Reference { VASurfaceID id; bool active; };
    std::vector<Reference> references;
};

struct HevcInput {
    std::optional<VAPictureParameterBufferHEVC> parameters;
    std::optional<VAIQMatrixBufferHEVC> iq_matrix;
    std::optional<VAPictureParameterBufferHEVCRext> range_extension;
    std::vector<VASliceParameterBufferHEVC> pending, slices;
    std::vector<std::byte> stream;

    VAStatus append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes);
    HevcDecodeData finish(VASurfaceID destination) const;
};

}  // namespace tegra::va
