#include "ivf.hpp"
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
void write_bytes(const std::byte *bytes, std::size_t size)
{
    std::cout.write(reinterpret_cast<const char *>(bytes), size);
    if (!std::cout)
        throw std::runtime_error("failed to write VP9 output");
}

struct Hardware {
    explicit Hardware(const char *node)
        : device(std::make_shared<tegra::DrmDevice>(node)), decoder(device), vic(device) {}

    void write_picture(const tegra::Vp9Decoded &frame)
    {
        const auto &layout = frame.layout;
        const unsigned row_bytes = layout.width * (layout.format == tegra::Pixel420::nv12 ? 1 : 2);
        const tegra::Nv12Layout linear{layout.width, layout.height, (row_bytes + 255) & ~255U};
        if (!destination || destination->size() < linear.size())
            destination = std::make_shared<tegra::GemBuffer>(device, linear.size());
        frame.detile(vic, destination, linear);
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

enum class Dump { probabilities, setup, headers, check_keyframes };

int dump(const char *path, Hardware *hardware, std::ifstream *counters = nullptr,
         const std::vector<std::byte> *rejected_packet = nullptr, Dump output = Dump::probabilities)
{
    tegra::tools::IvfInput stream(path, "VP90");
    tegra::Vp9ForwardContexts contexts;
    tegra::Vp9ReferenceMap references{};
    std::array<unsigned, 8> pitches{};
    tegra::Vp9ReferenceGeometry storage{};
    std::optional<tegra::Vp9Frame> previous;
    unsigned frames = 0, adapted_frames = 0;
    const auto replay = [&](const std::vector<std::byte> &bytes) {
        auto frame = tegra::parse_vp9_frame(bytes, references, previous ? &*previous : nullptr);
        if (frame.display_reference)
            return;
        storage = tegra::vp9_xavier_storage(frame, storage);
        if (output == Dump::check_keyframes) {
            if (frame.key) {
                const auto offset = frame.header_bytes + frame.compressed_bytes;
                const auto begin = bytes.begin() + offset;
                const auto end = bytes.end();
                // A terminal pad added by the SDK should be added by the
                // assembler rather than passed as part of the NVENC tile.
                const bool padded = end - begin > 1 && end[-1] == std::byte{0} &&
                                    (std::to_integer<unsigned>(end[-2]) & 0xe0) == 0xc0;
                if (tegra::vp9_xavier_key_frame(frame.width, frame.height, frame.quantizer,
                        frame.filter_level, {begin, padded ? end - 1 : end}) != bytes)
                    throw std::runtime_error("assembled VP9 keyframe differs from the capture");
            }
        } else if (output == Dump::headers) {
            std::cout << frame.key << ',' << frame.width << ',' << frame.height << ','
                      << frame.header_bytes << ',' << frame.compressed_bytes << ','
                      << frame.tile_columns_log2 << ',' << frame.tile_rows_log2 << ','
                      << frame.quantizer << ',' << frame.filter_level << '\n';
        } else {
            const auto probabilities = contexts.prepare(bytes, frame);
            tegra::Vp9EntropyCounts counts;
            if (counters && !counters->read(reinterpret_cast<char *>(counts.data()), counts.size()))
                throw std::invalid_argument("missing VP9 counter table for a coded picture");
            contexts.commit(frame, probabilities, counters ? &counts : nullptr);
            adapted_frames += !frame.frame_parallel && frame.refresh_context;
            if (output == Dump::setup) {
                const auto length = bytes.size() - frame.header_bytes - frame.compressed_bytes;
                std::array<unsigned, 3> reference_pitches{};
                for (unsigned ref = 0; ref < reference_pitches.size(); ++ref)
                    reference_pitches[ref] = pitches[frame.references[ref]];
                const auto setup = tegra::vp9_xavier_picture_setup(frame, previous ? &*previous : nullptr,
                                                                   probabilities, length, references, storage,
                                                                   reference_pitches);
                write_bytes(setup.data(), setup.size());
            } else {
                write_bytes(probabilities.table.data(), probabilities.table.size());
            }
        }
        for (unsigned index = 0; index < references.size(); ++index)
            if (frame.refresh_refs & (1U << index)) {
                references[index] = tegra::vp9_reference_geometry(frame);
                pitches[index] = tegra::vp9_xavier_pitch_samples(storage.width, frame.depth);
            }
        previous = std::move(frame);
    };
    std::vector<std::byte> bytes;
    while (stream.read(bytes)) {
        if (hardware) {
            for (const auto &picture : hardware->decoder.decode(bytes))
                hardware->write_picture(picture);
            if (!frames && rejected_packet) {
                bool rejected = false;
                try {
                    hardware->decoder.decode(*rejected_packet);
                } catch (const std::invalid_argument &failure) {
                    std::cerr << "rejected inserted packet: " << failure.what() << '\n';
                    rejected = true;
                }
                if (!rejected)
                    throw std::runtime_error("invalid VP9 packet was not rejected during preflight");
            }
        } else {
            const auto members = tegra::split_vp9_packet(bytes);
            if (members.size() == 1 && members.front().bytes == bytes.size()) {
                replay(bytes);
            } else {
                for (const auto &range : members) {
                    const auto begin = bytes.begin() + range.offset;
                    replay({begin, begin + range.bytes});
                }
            }
        }
        ++frames;
    }
    if (!frames)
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
        if (argc == 3 && std::string_view(argv[1]) == "--headers")
            return dump(argv[2], nullptr, nullptr, nullptr, Dump::headers);
        if (argc == 3 && std::string_view(argv[1]) == "--check-keyframes")
            return dump(argv[2], nullptr, nullptr, nullptr, Dump::check_keyframes);
        if (argc == 4 && (std::string_view(argv[1]) == "--counters" || std::string_view(argv[1]) == "--setup")) {
            std::ifstream counters(argv[2], std::ios::binary);
            if (!counters)
                throw std::invalid_argument("could not open the VP9 counter file");
            return dump(argv[3], nullptr, &counters, nullptr,
                        std::string_view(argv[1]) == "--setup" ? Dump::setup : Dump::probabilities);
        }
        if ((argc == 4 || argc == 5) && std::string_view(argv[1]) == "--decode") {
            std::ifstream soc("/sys/devices/soc0/soc_id");
            unsigned id = 0;
            if (!(soc >> id) || id != 25)
                throw std::runtime_error("this probe requires Tegra194");
            std::vector<std::byte> rejected;
            if (argc == 5) {
                std::ifstream packet(argv[4], std::ios::binary | std::ios::ate);
                const auto length = packet.tellg();
                if (length <= 0 || length > (1U << 24))
                    throw std::invalid_argument("invalid VP9 rejection fixture length");
                rejected.resize(static_cast<std::size_t>(length));
                packet.seekg(0);
                if (!packet.read(reinterpret_cast<char *>(rejected.data()), length))
                    throw std::invalid_argument("could not load the VP9 rejection fixture");
            }
            Hardware hardware(argv[2]);
            return dump(argv[3], &hardware, nullptr, argc == 5 ? &rejected : nullptr);
        }
        std::cerr << "usage: tegra-vp9-forward-contexts [--headers | --check-keyframes | --decode DRM_NODE | --counters COUNTER_FILE | --setup COUNTER_FILE] input.ivf [REJECT_AFTER_FIRST] > output.bin\n";
        return 2;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
