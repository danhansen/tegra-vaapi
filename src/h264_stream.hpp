#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace tegra {

inline constexpr std::array<std::byte, 16> h264_stream_end{
    std::byte{0}, std::byte{0}, std::byte{1}, std::byte{11},
    std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
    std::byte{0}, std::byte{0}, std::byte{1}, std::byte{11},
};

std::optional<unsigned> h264_mvc_view(const std::byte *nal, std::size_t size);

enum class SlicePiece { complete, begin, continuation, end };

struct H264SliceStream {
    std::vector<std::byte> bytes;
    // The last entry is the byte offset of the end-of-stream NAL.
    std::vector<std::uint32_t> offsets;
};

class H264Slices {
public:
    H264Slices(std::size_t max_bytes, std::size_t max_slices);
    void append(SlicePiece piece, const std::byte *buffer, std::size_t buffer_size,
                std::size_t offset, std::size_t count);
    H264SliceStream finish() const;

private:
    std::size_t max_bytes_, max_slices_;
    std::vector<std::byte> bytes_;
    std::vector<std::uint32_t> offsets_;
    bool partial_ = false;
};

}  // namespace tegra
