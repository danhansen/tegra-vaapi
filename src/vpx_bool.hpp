#pragma once

#include <cstddef>
#include <stdexcept>
#include <vector>

namespace tegra {

// VP8 and VP9 Boolean arithmetic reader with a hard partition boundary.
class VpxBoolDecoder {
public:
    VpxBoolDecoder(const std::vector<std::byte> &bytes, std::size_t start, std::size_t end)
        : bytes_(bytes), byte_(start), end_(end)
    {
        if (start >= end || end > bytes.size())
            throw std::invalid_argument("invalid VPx Boolean partition bounds");
        value_ = std::to_integer<unsigned>(bytes_[byte_++]);
    }

    bool read(unsigned probability = 128)
    {
        const auto split = 1 + (((range_ - 1) * probability) >> 8);
        const bool one = value_ >= split;
        if (one) {
            value_ -= split;
            range_ -= split;
        } else {
            range_ = split;
        }
        while (range_ < 128) {
            if (byte_ == end_)
                throw std::invalid_argument("truncated VPx Boolean code");
            const auto next = std::to_integer<unsigned>(bytes_[byte_]);
            range_ <<= 1;
            value_ = (value_ << 1) | ((next >> (7 - bit_)) & 1);
            if (++bit_ == 8) {
                ++byte_;
                bit_ = 0;
            }
        }
        return one;
    }

    unsigned literal(unsigned n)
    {
        unsigned result = 0;
        for (unsigned i = 0; i < n; ++i)
            result = (result << 1) | unsigned(read());
        return result;
    }

    void finish_vp9_header()
    {
        if (byte_ != end_ && (std::to_integer<unsigned>(bytes_[byte_++]) & (255U >> bit_)))
            throw std::invalid_argument("nonzero VP9 compressed-header padding");
        while (byte_ < end_)
            if (bytes_[byte_++] != std::byte{0})
                throw std::invalid_argument("nonzero VP9 compressed-header padding");
    }

private:
    const std::vector<std::byte> &bytes_;
    std::size_t byte_, end_;
    unsigned bit_ = 0, value_, range_ = 255;
};

}  // namespace tegra
