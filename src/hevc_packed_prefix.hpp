#pragma once

#include <cstddef>
#include <optional>
#include <vector>

namespace tegra {

constexpr std::size_t hevc_max_packed_prefix_bytes = 8192;

class HevcPackedPrefix {
public:
    static HevcPackedPrefix parse(const std::vector<std::byte> &bytes, bool escaped);
    void append(HevcPackedPrefix incoming);
    bool permits_picture_type(unsigned type) const { return !aud_picture_type_ || *aud_picture_type_ >= type; }
    const std::vector<std::byte> &aud() const { return aud_; }
    const std::vector<std::byte> &sei() const { return sei_; }

private:
    std::vector<std::byte> aud_, sei_;
    std::optional<unsigned> aud_picture_type_;
};

}  // namespace tegra
