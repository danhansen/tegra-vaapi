#pragma once

#include "nvdec_mpeg4_setup.hpp"

#include <va/va.h>

#include <optional>

namespace tegra::va {

struct Mpeg4DecodeData {
    Mpeg4Picture picture;
    std::vector<std::byte> vop;
    std::array<VASurfaceID, 2> references;
    std::uint64_t id = 0;
};

class Mpeg4Input {
public:
    VAStatus append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes);
    std::array<VASurfaceID, 2> references() const;
    Mpeg4DecodeData finish(unsigned width, unsigned height) const;

private:
    std::optional<VAPictureParameterBufferMPEG4> parameters_;
    std::optional<VAIQMatrixBufferMPEG4> matrices_;
    std::optional<VASliceParameterBufferMPEG4> slice_;
    std::vector<std::byte> payload_;
};

} // namespace tegra::va
