#include "h264_stream.hpp"

#include <array>
#include <limits>
#include <stdexcept>

namespace tegra {

std::optional<unsigned> h264_mvc_view(const std::byte *nal, std::size_t size)
{
    if (size < 5 || (std::to_integer<unsigned>(nal[0]) & 0x9f) != 20 ||
        (std::to_integer<unsigned>(nal[1]) & 0x80))
        return std::nullopt;
    const auto low = std::to_integer<unsigned>(nal[3]);
    const auto view = (std::to_integer<unsigned>(nal[2]) << 2) | (low >> 6);
    if (!(low & 1) || !view)
        return std::nullopt;
    return view;
}

namespace {

constexpr std::array start_code{std::byte{0}, std::byte{0}, std::byte{1}};
}  // namespace

H264Slices::H264Slices(std::size_t max_bytes, std::size_t max_slices)
    : max_bytes_(max_bytes), max_slices_(max_slices)
{
    if (max_bytes_ < h264_stream_end.size() || max_bytes_ > std::numeric_limits<std::uint32_t>::max() ||
        !max_slices_ || max_slices_ > std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("invalid H.264 slice limits");
}

void H264Slices::append(SlicePiece piece, const std::byte *buffer, std::size_t buffer_size,
                        std::size_t offset, std::size_t count)
{
    if (!buffer || !count || offset > buffer_size || count > buffer_size - offset)
        throw std::invalid_argument("H.264 slice data range is outside its buffer");
    bool starts = false;
    switch (piece) {
    case SlicePiece::complete:
    case SlicePiece::begin:
        starts = true;
        break;
    case SlicePiece::continuation:
    case SlicePiece::end:
        break;
    default:
        throw std::invalid_argument("unknown H.264 slice piece");
    }
    if (starts == partial_)
        throw std::invalid_argument("H.264 slice pieces are out of order");
    if (starts && offsets_.size() == max_slices_)
        throw std::length_error("H.264 slice count limit");
    const auto prefix = starts ? start_code.size() : 0;
    const auto remaining = max_bytes_ - h264_stream_end.size() - bytes_.size();
    if (prefix > remaining || count > remaining - prefix)
        throw std::length_error("H.264 slice stream limit");

    if (starts && offsets_.size() == offsets_.capacity()) {
        const auto capacity = offsets_.capacity();
        const auto next = capacity <= max_slices_ / 2 ? capacity * 2 : max_slices_;
        offsets_.reserve(next ? next : 1);
    }
    // Allocate before mutating either vector so a failed append is retryable.
    const auto required = bytes_.size() + prefix + count;
    if (required > bytes_.capacity()) {
        const auto capacity = bytes_.capacity();
        const auto limit = max_bytes_ - h264_stream_end.size();
        const auto doubled = capacity <= limit / 2 ? capacity * 2 : limit;
        bytes_.reserve(required > doubled ? required : doubled);
    }
    if (starts) {
        offsets_.push_back(static_cast<std::uint32_t>(bytes_.size()));
        bytes_.insert(bytes_.end(), start_code.begin(), start_code.end());
    }
    bytes_.insert(bytes_.end(), buffer + offset, buffer + offset + count);
    partial_ = piece == SlicePiece::begin || piece == SlicePiece::continuation;
}

H264SliceStream H264Slices::finish() const
{
    if (partial_ || offsets_.empty())
        throw std::invalid_argument("H.264 picture has incomplete slice data");
    H264SliceStream stream{bytes_, offsets_};
    stream.offsets.push_back(static_cast<std::uint32_t>(stream.bytes.size()));
    stream.bytes.insert(stream.bytes.end(), h264_stream_end.begin(), h264_stream_end.end());
    return stream;
}

}  // namespace tegra
