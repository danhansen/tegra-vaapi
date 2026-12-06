#pragma once

#include "nvdec_vc1_setup.hpp"

#include <optional>
#include <va/va.h>

namespace tegra::va {

struct Vc1DecodeData {
    Vc1Picture picture;
    std::vector<std::byte> annex_b;
    std::array<VASurfaceID, 2> references;
    std::uint64_t id = 0;
};

class Vc1Input {
public:
    explicit Vc1Input(Vc1Profile profile) : profile_(profile) {}
    VAStatus append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes);
    std::array<VASurfaceID, 2> references() const;
    Vc1DecodeData finish(unsigned width, unsigned height);

private:
    VAStatus append_slices(const std::vector<std::byte> &bytes);

    const Vc1Profile profile_;
    std::optional<VAPictureParameterBufferVC1> parameters_;
    std::vector<VASliceParameterBufferVC1> pending_;
    std::vector<std::byte> annex_b_;
    std::optional<unsigned> last_row_;
};

} // namespace tegra::va
