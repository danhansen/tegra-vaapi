#include "nvdec_vp9.hpp"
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

void write_bytes(const std::byte *bytes, std::size_t size)
{
    std::cout.write(reinterpret_cast<const char *>(bytes), size);
    if (!std::cout)
        throw std::runtime_error("failed to write VP9 output");
}

struct Hardware {
    explicit Hardware(const char *node)
        : device(std::make_shared<tegra::DrmDevice>(node)), decoder(device), vic(device) {}

    void write_picture(const std::vector<std::byte> &packet)
    {
        const auto frame = decoder.decode(packet);
        const auto &layout = frame.layout;
        const bool ten = layout.format == tegra::Pixel420::p010;
        const unsigned row_bytes = layout.width * (ten ? 2 : 1);
        const tegra::Nv12Layout linear{layout.width, layout.height, (row_bytes + 255) & ~255U};
        if (!destination || destination->size() < linear.size())
            destination = std::make_shared<tegra::GemBuffer>(device, linear.size());
        frame.detile(vic, destination, linear.stride);
        const auto map = destination->map_cpu();
        for (unsigned y = 0; y < linear.height * 3 / 2; ++y)
            write_bytes(map.data() + y * linear.stride, row_bytes);
        std::cerr << frame.intra_blocks << " intra and " << frame.inter_blocks << " inter 8x8 blocks\n";
    }

    std::shared_ptr<tegra::DrmDevice> device;
    tegra::NvdecVp9 decoder;
    tegra::Vic42 vic;
    std::shared_ptr<tegra::GemBuffer> destination;
};

int dump(const char *path, Hardware *hardware, std::ifstream *counters = nullptr)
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
    unsigned frames = 0, adapted_frames = 0;
    while (stream.peek() != std::char_traits<char>::eof()) {
        std::array<unsigned char, 12> header{};
        stream.read(reinterpret_cast<char *>(header.data()), header.size());
        const auto size = packet_size(header);
        if (!stream || !size || size > (1U << 26))
            throw std::invalid_argument("invalid IVF packet header");
        std::vector<std::byte> bytes(size);
        if (!stream.read(reinterpret_cast<char *>(bytes.data()), bytes.size()))
            throw std::invalid_argument("truncated IVF packet");
        if (hardware) {
            hardware->write_picture(bytes);
        } else {
            auto frame = tegra::parse_vp9_frame(bytes, references, previous ? &*previous : nullptr);
            const auto probabilities = contexts.prepare(bytes, frame);
            tegra::Vp9EntropyCounts counts;
            if (counters && !counters->read(reinterpret_cast<char *>(counts.data()), counts.size()))
                throw std::invalid_argument("missing VP9 counter table for an IVF packet");
            contexts.commit(frame, probabilities, counters ? &counts : nullptr);
            adapted_frames += !frame.frame_parallel && frame.refresh_context;
            for (unsigned index = 0; index < references.size(); ++index)
                if (frame.refresh_refs & (1U << index))
                    references[index] = tegra::vp9_reference_geometry(frame);
            previous = std::move(frame);
            write_bytes(probabilities.table.data(), probabilities.table.size());
        }
        ++frames;
    }
    if (!stream.eof() || !frames)
        throw std::invalid_argument("could not read VP9 frames from IVF");
    if (counters && (counters->peek() != std::char_traits<char>::eof() || !counters->eof()))
        throw std::invalid_argument("VP9 counter file has extra data or a read error");
    if (counters)
        std::cerr << "backward-adapted frames: " << adapted_frames << '\n';
    return 0;
}
}  // namespace

int main(int argc, char **argv)
{
    try {
        if (argc == 2)
            return dump(argv[1], nullptr);
        if (argc == 4 && std::string_view(argv[1]) == "--counters") {
            std::ifstream counters(argv[2], std::ios::binary);
            if (!counters)
                throw std::invalid_argument("could not open the VP9 counter file");
            return dump(argv[3], nullptr, &counters);
        }
        if (argc == 4 && std::string_view(argv[1]) == "--decode") {
            std::ifstream soc("/sys/devices/soc0/soc_id");
            unsigned id = 0;
            if (!(soc >> id) || id != 25)
                throw std::runtime_error("this probe requires Tegra194");
            Hardware hardware(argv[2]);
            return dump(argv[3], &hardware);
        }
        std::cerr << "usage: tegra-vp9-forward-contexts [--decode DRM_NODE | --counters COUNTER_FILE] input.ivf > output.bin\n";
        return 2;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
