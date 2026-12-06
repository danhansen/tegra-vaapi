#pragma once

#include "nvdec_mpeg2.hpp"

#include <va/va.h>

#include <optional>

namespace tegra::va {

struct Mpeg2DecodeData {
    Mpeg2Picture picture;
    Mpeg2SliceStream stream;
    std::array<VASurfaceID, 2> references;
    std::uint64_t id = 0;
    bool first_field = false;
    std::optional<std::pair<Mpeg2Picture, Mpeg2SliceStream>> second_field;
};

class Mpeg2Input {
public:
    VAStatus append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes);
    std::array<VASurfaceID, 2> references() const;
    bool is_second_p_field() const;
    Mpeg2DecodeData finish(unsigned width, unsigned height) const;

private:
    VAStatus append_slice_data(const std::vector<std::byte> &bytes);

    std::optional<VAPictureParameterBufferMPEG2> parameters_;
    std::optional<VAIQMatrixBufferMPEG2> matrices_;
    std::vector<VASliceParameterBufferMPEG2> pending_;
    std::vector<std::vector<std::byte>> slices_;
    std::size_t payload_size_ = 0;
    std::optional<unsigned> last_slice_position_;
};

} // namespace tegra::va
