#include "vp9_header.hpp"
#include "vp9_probability.hpp"

#include <optional>
#include <string_view>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
std::uint32_t packet_size(const std::array<unsigned char, 12> &header)
{
    std::uint32_t size = 0;
    for (unsigned i = 0; i < 4; ++i)
        size |= std::uint32_t(header[i]) << (8 * i);
    return size;
}

int dump(const char *path)
{
    std::ifstream stream(path, std::ios::binary);
    std::array<char, 32> container{};
    stream.read(container.data(), container.size());
    if (!stream || std::string_view(container.data(), 8) != std::string_view("DKIF\0\0\x20\0", 8) ||
        std::string_view(container.data() + 8, 4) != "VP90")
        throw std::invalid_argument("expected an IVF VP9 file with a 32-byte header");

    tegra::Vp9ForwardContexts contexts;
    tegra::Vp9ReferenceMap references{};
    std::optional<tegra::Vp9Frame> previous;
    unsigned frames = 0;
    while (stream.peek() != std::char_traits<char>::eof()) {
        std::array<unsigned char, 12> header{};
        stream.read(reinterpret_cast<char *>(header.data()), header.size());
        const auto size = packet_size(header);
        if (!stream || !size || size > (1U << 26))
            throw std::invalid_argument("invalid IVF packet header");
        std::vector<std::byte> bytes(size);
        if (!stream.read(reinterpret_cast<char *>(bytes.data()), bytes.size()))
            throw std::invalid_argument("truncated IVF packet");
        auto frame = tegra::parse_vp9_frame(bytes, references, previous ? &*previous : nullptr);
        const auto probabilities = contexts.prepare(bytes, frame);
        contexts.commit(frame, probabilities);
        for (unsigned index = 0; index < references.size(); ++index)
            if (frame.refresh_refs & (1U << index))
                references[index] = tegra::vp9_reference_geometry(frame);
        previous = std::move(frame);
        std::cout.write(reinterpret_cast<const char *>(probabilities.table.data()), probabilities.table.size());
        if (!std::cout)
            throw std::runtime_error("failed to write the VP9 probability table");
        ++frames;
    }
    if (!stream.eof() || !frames)
        throw std::invalid_argument("could not read VP9 frames from IVF");
    return 0;
}
}  // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::cerr << "usage: tegra-vp9-forward-contexts input.ivf > probabilities.bin\n";
        return 2;
    }
    try {
        return dump(argv[1]);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
