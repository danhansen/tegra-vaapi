#pragma once

#include "nvdec_vc1_setup.hpp"

#include <optional>
#include <va/va.h>

namespace tegra::va {

enum class Vc1Field { none, first, second };

constexpr unsigned vc1_field_type(unsigned pair, bool first)
{
    const auto field_bit = (pair >> (first ? 1 : 0)) & 1;
    return (pair >= 4 ? 3 : 1) + field_bit;
}

struct Vc1DecodeData {
    Vc1Picture picture;
    std::vector<std::byte> stream;
    std::array<VASurfaceID, 2> references;
    Vc1Field field;
    bool top_field_first;
    std::vector<std::byte> second_field;
    std::uint64_t id = 0;
};

class Vc1Input {
public:
    explicit Vc1Input(Vc1Profile profile) : profile_(profile) {}
    VAStatus append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes);
    std::array<VASurfaceID, 2> references() const;
    bool is_second_p_field() const;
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
