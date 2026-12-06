#include "nvenc_hevc_references.hpp"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>

#define CHECK(expression) do { if (!(expression)) std::abort(); } while (false)

int main()
{
    using tegra::NvencHevcReference;
    using tegra::pack_nvenc_hevc_references;

    auto empty = pack_nvenc_hevc_references(0, {});
    std::array<std::byte, 0xa8> expected{};
    std::fill_n(expected.begin(), 16, std::byte{0xfe});
    std::fill_n(expected.begin() + 16, 144, std::byte{0xff});
    CHECK(empty.temporal == expected);
    CHECK(std::all_of(empty.relocation_indices.begin(), empty.relocation_indices.end(),
                      [](auto index) { return index == std::byte{0xff}; }));

    auto p = expected;
    p[0] = std::byte{0};
    p[0x10] = std::byte{1};
    std::fill_n(p.begin() + 0x20, 16, std::byte{0});
    p[0x21] = std::byte{1};
    std::fill_n(p.begin() + 0xa0, 8, std::byte{0xfe});
    const auto old_path = pack_nvenc_hevc_references(1, NvencHevcReference{0, 0});
    CHECK(old_path.temporal == p && old_path.negative_delta_minus1 == 0);
    CHECK(old_path.relocation_indices[0] == std::byte{0});

    // SDK Main and Main10, first B picture in the -nbf 2 sequence.
    auto b = p;
    b[8] = std::byte{2};
    b[0x18] = std::byte{0xfe};
    std::fill_n(b.begin() + 0x30, 16, std::byte{0});
    b[0x23] = std::byte{0xfe}; // -512
    b[0x30] = std::byte{0x80}; // -128
    b[0x31] = std::byte{0xff};
    b[0x33] = std::byte{1};
    b[0xa0] = std::byte{0};
    const auto first_b = pack_nvenc_hevc_references(1, NvencHevcReference{0, 0}, NvencHevcReference{1, 3});
    auto indices = empty.relocation_indices;
    indices[0] = std::byte{0};
    indices[8] = std::byte{1};
    CHECK(first_b.temporal == b && first_b.relocation_indices == indices);
    CHECK(first_b.negative_delta_minus1 == 0 && first_b.positive_delta_minus1 == 1);

    // SDK -nbf 1 after the logical anchor pool wraps: L0 is physically bound after L1.
    b[0] = std::byte{4};
    b[8] = std::byte{0};
    b[0x18] = std::byte{0xff};
    b[0x23] = std::byte{0xff};
    b[0x30] = std::byte{0};
    indices[0] = std::byte{1};
    indices[8] = std::byte{0};
    const auto wrapped = pack_nvenc_hevc_references(5, NvencHevcReference{2, 4}, NvencHevcReference{0, 6});
    CHECK(wrapped.temporal == b && wrapped.relocation_indices == indices);
    CHECK(wrapped.negative_delta_minus1 == 0 && wrapped.positive_delta_minus1 == 0);

    for (const auto future : {NvencHevcReference{2, 7}, {0, 5}, {16, 6}, {0, 256}}) {
        try {
            pack_nvenc_hevc_references(5, NvencHevcReference{2, 4}, future);
            std::abort();
        } catch (const std::invalid_argument &) {}
    }
}
