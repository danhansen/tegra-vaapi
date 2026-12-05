#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <vector>

namespace tegra {

class Rbsp {
public:
    void bit(bool set)
    {
        if (used_ == 0)
            bytes_.push_back(0);
        if (set)
            bytes_.back() |= 0x80U >> used_;
        used_ = (used_ + 1) % 8;
    }

    void bits(std::uint64_t value, unsigned count)
    {
        if (count > 64)
            throw std::invalid_argument("RBSP bit field exceeds 64 bits");
        while (count)
            bit((value >> --count) & 1);
    }

    void ue(std::uint64_t value)
    {
        if (value == std::numeric_limits<std::uint64_t>::max())
            throw std::invalid_argument("RBSP Exp-Golomb value cannot be represented");
        const auto code = value + 1;
        unsigned length = 0;
        for (auto remaining = code; remaining; remaining >>= 1)
            ++length;
        bits(0, length - 1);
        bits(code, length);
    }

    void se(int value)
    {
        const auto wide = static_cast<std::int64_t>(value);
        ue(wide <= 0 ? -2 * wide : 2 * wide - 1);
    }

    void finish(std::vector<std::byte> &annex_b, std::initializer_list<unsigned> header)
    {
        bit(true);
        while (used_)
            bit(false);
        annex_b.insert(annex_b.end(), {std::byte{0}, std::byte{0}, std::byte{0},
                                     std::byte{1}});
        for (auto value : header)
            annex_b.push_back(static_cast<std::byte>(value));
        unsigned zeros = 0;
        for (auto value : bytes_) {
            if (zeros == 2 && value <= 3) {
                annex_b.push_back(std::byte{3});
                zeros = 0;
            }
            annex_b.push_back(static_cast<std::byte>(value));
            zeros = value ? 0 : zeros + 1;
        }
    }

private:
    std::vector<std::uint8_t> bytes_;
    unsigned used_ = 0;
};

}  // namespace tegra
