#pragma once

#include <cstddef>
#include <vector>

namespace tegra::test {

enum class Vp8TestPicture { key, hidden_alt, refresh_golden_and_last, copy_references };

inline std::vector<std::byte> vp8_packet(Vp8TestPicture picture)
{
    const bool key = picture == Vp8TestPicture::key;
    const auto length = key ? 13U : 14U;
    const auto tag = (length << 5) | (picture != Vp8TestPicture::hidden_alt ? 16U : 0U) | unsigned(!key);
    std::vector<std::byte> bytes{std::byte(tag), std::byte(tag >> 8), std::byte(tag >> 16)};
    if (key)
        bytes.insert(bytes.end(), {std::byte{0x9d}, std::byte{0x01}, std::byte{0x2a},
                                  std::byte{0x40}, std::byte{0x01}, std::byte{0xf0}, std::byte{0}});
    const auto start = bytes.size();
    // These Boolean prefix bytes encode the reference operations. The
    // synthetic transport treats macroblock and token data as opaque.
    bytes.resize(start + length);
    bytes[start + 2] = key ? std::byte{0x08} : std::byte{0x20};
    switch (picture) {
    case Vp8TestPicture::key: bytes[start + 3] = std::byte{0x08}; break;
    case Vp8TestPicture::hidden_alt: bytes[start + 3] = std::byte{0x10}; break;
    case Vp8TestPicture::refresh_golden_and_last:
        bytes[start + 3] = std::byte{0x20};
        bytes[start + 4] = std::byte{0xc0};
        break;
    case Vp8TestPicture::copy_references: bytes[start + 3] = std::byte{0x0a}; break;
    }
    bytes.push_back(std::byte{0x80});
    return bytes;
}

}  // namespace tegra::test
