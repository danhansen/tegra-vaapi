#include "nvenc_h264_references.hpp"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>

#define CHECK(expression) do { if (!(expression)) std::abort(); } while (false)

int main()
{
    using tegra::NvencH264Reference;
    using tegra::NvencH264ReferenceList;
    using tegra::pack_nvenc_h264_references;

    std::array<std::byte, 0xa8> expected{};
    std::fill_n(expected.begin(), 16, std::byte{0xfe});
    std::fill_n(expected.begin() + 16, 144, std::byte{0xff});
    CHECK(pack_nvenc_h264_references(0, {}, {}) == expected);

    // The existing one-anchor P-picture layout.
    auto p = expected;
    p[0] = std::byte{0};
    p[0x10] = std::byte{1};
    for (unsigned row = 0; row < 8; ++row) {
        p[0x20 + 16 * row] = std::byte{0};
        p[0x21 + 16 * row] = std::byte{1};
        p[0xa0 + row] = std::byte{0xfe};
    }
    CHECK(pack_nvenc_h264_references(1, {NvencH264Reference{0, 0}}, {}) == p);

    // NVIDIA -bf 2, second GOP, first B picture. L0 and L1 share the future anchor.
    auto b = expected;
    b[0] = std::byte{0x0c};
    b[1] = std::byte{0x0e};
    b[8] = std::byte{0x0e};
    b[0x10] = std::byte{1};
    b[0x11] = std::byte{0xfe};
    b[0x18] = std::byte{0xfe};
    b[0x20] = std::byte{85};
    b[0x21] = std::byte{0};
    std::fill_n(b.begin() + 0xa0, 8, std::byte{0xfc});
    b[0xa0] = std::byte{2};
    const NvencH264ReferenceList l0{NvencH264Reference{6, 0}, NvencH264Reference{7, 3}};
    const NvencH264ReferenceList l1{NvencH264Reference{7, 3}};
    CHECK(pack_nvenc_h264_references(1, l0, l1) == b);

    b[0x10] = std::byte{2};
    b[0x11] = std::byte{0xff};
    b[0x18] = std::byte{0xff};
    b[0x20] = std::byte{171};
    CHECK(pack_nvenc_h264_references(2, l0, l1) == b);

    for (const auto bad : {NvencH264Reference{16, 0}, {0, 129}, {7, 2}}) {
        try {
            pack_nvenc_h264_references(0, {bad}, l1);
            std::abort();
        } catch (const std::invalid_argument &) {}
    }
}
