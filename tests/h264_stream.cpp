#include "h264_stream.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <stdexcept>

#define CHECK(expression) do { if (!(expression)) std::abort(); } while (false)

int main()
{
    using tegra::SlicePiece;
    constexpr std::array packet{
        std::byte{0xff}, std::byte{0x65}, std::byte{0x1a}, std::byte{0xff},
        std::byte{0x41}, std::byte{0x49},
    };
    tegra::H264Slices picture(28, 2);
    picture.append(SlicePiece::begin, packet.data(), packet.size(), 1, 1);
    try {
        picture.append(SlicePiece::complete, packet.data(), packet.size(), 4, 2);
        std::abort();
    } catch (const std::invalid_argument &) {}
    try {
        picture.finish();
        std::abort();
    } catch (const std::invalid_argument &) {}
    try {
        picture.append(static_cast<SlicePiece>(4), packet.data(), packet.size(), 2, 1);
        std::abort();
    } catch (const std::invalid_argument &) {}
    picture.append(SlicePiece::continuation, packet.data(), packet.size(), 2, 1);
    picture.append(SlicePiece::end, packet.data(), packet.size(), 2, 1);
    picture.append(SlicePiece::complete, packet.data(), packet.size(), 4, 2);
    try {
        picture.append(SlicePiece::complete, packet.data(), packet.size(), 4, 2);
        std::abort();
    } catch (const std::length_error &) {}
    const auto stream = picture.finish();
    CHECK(stream.offsets == (std::vector<std::uint32_t>{0, 6, 11}));
    CHECK(stream.bytes.size() == 27);
    CHECK(stream.bytes.at(2) == std::byte{1} && stream.bytes.at(3) == std::byte{0x65});
    CHECK(stream.bytes.at(4) == std::byte{0x1a} && stream.bytes.at(9) == std::byte{0x41});
    const std::array<std::byte, 16> terminator{
        std::byte{0}, std::byte{0}, std::byte{1}, std::byte{11},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
        std::byte{0}, std::byte{0}, std::byte{1}, std::byte{11},
    };
    CHECK(std::equal(terminator.begin(), terminator.end(), stream.bytes.begin() + 11));

    tegra::H264Slices bounded(20, 1);
    try {
        bounded.append(SlicePiece::complete, packet.data(), packet.size(), 4, 3);
        std::abort();
    } catch (const std::invalid_argument &) {}
    try {
        bounded.append(SlicePiece::complete, packet.data(), packet.size(), 4, 2);
        std::abort();
    } catch (const std::length_error &) {}
    bounded.append(SlicePiece::complete, packet.data(), packet.size(), 4, 1);
    CHECK(bounded.finish().bytes.size() == 20);
}
