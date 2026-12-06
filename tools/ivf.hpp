#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace tegra::tools {

class IvfInput {
public:
    IvfInput(const char *path, std::string_view fourcc) : stream_(path, std::ios::binary)
    {
        std::array<char, 32> header{};
        stream_.read(header.data(), header.size());
        if (!stream_ || std::string_view(header.data(), 8) != std::string_view("DKIF\0\0\x20\0", 8) ||
            std::string_view(header.data() + 8, 4) != fourcc)
            throw std::invalid_argument("unexpected IVF codec or container header");
    }

    bool read(std::vector<std::byte> &packet)
    {
        if (stream_.peek() == std::char_traits<char>::eof() && stream_.eof())
            return false;
        std::array<unsigned char, 12> header{};
        stream_.read(reinterpret_cast<char *>(header.data()), header.size());
        std::uint32_t size = 0;
        for (unsigned i = 0; i < 4; ++i)
            size |= std::uint32_t(header[i]) << (8 * i);
        if (!stream_ || !size || size > (1U << 26))
            throw std::invalid_argument("invalid IVF packet header");
        packet.resize(size);
        if (!stream_.read(reinterpret_cast<char *>(packet.data()), packet.size()))
            throw std::invalid_argument("truncated IVF packet");
        return true;
    }

private:
    std::ifstream stream_;
};

}  // namespace tegra::tools
