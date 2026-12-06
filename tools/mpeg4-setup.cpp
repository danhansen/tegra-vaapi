#include "mpeg-playback.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>

namespace {

using Matrix = std::array<std::uint8_t, 64>;
constexpr Matrix default_intra{
     8,17,18,19,21,23,25,27, 17,18,19,21,23,25,27,28,
    20,21,22,23,24,26,28,30, 21,22,23,24,26,28,30,32,
    22,23,24,26,28,30,32,35, 23,24,26,28,30,32,35,38,
    25,26,28,30,32,35,38,41, 27,28,30,32,35,38,41,45,
};
constexpr Matrix default_non_intra{
    16,17,18,19,20,21,22,23, 17,18,19,20,21,22,23,24,
    18,19,20,21,22,23,24,25, 19,20,21,22,23,24,26,27,
    20,21,22,23,25,26,27,28, 21,22,23,24,26,27,28,30,
    22,23,24,26,27,28,30,31, 23,24,25,27,28,30,31,33,
};

class Bits {
public:
    Bits(const std::byte *data, std::size_t size) : data_(data), size_(size) {}

    unsigned read(unsigned count)
    {
        unsigned value = 0;
        while (count--) {
            if (position_ / 8 >= size_)
                throw std::invalid_argument("truncated MPEG-4 header");
            const auto byte = std::to_integer<unsigned>(data_[position_ / 8]);
            value = value * 2 + ((byte >> (7 - position_ % 8)) & 1);
            ++position_;
        }
        return value;
    }

    void marker()
    {
        if (!read(1))
            throw std::invalid_argument("missing MPEG-4 marker bit");
    }

    Matrix matrix()
    {
        Matrix scanned{};
        std::size_t read_count = 0;
        for (; read_count < scanned.size(); ++read_count) {
            const auto weight = read(8);
            if (!weight)
                break;
            scanned[read_count] = static_cast<std::uint8_t>(weight);
        }
        if (!read_count)
            throw std::invalid_argument("empty MPEG-4 quantization matrix");
        std::fill(scanned.begin() + read_count, scanned.end(), scanned[read_count - 1]);
        return tegra::mpeg2_matrix_to_raster(scanned);
    }

private:
    const std::byte *data_;
    std::size_t size_, position_ = 0;
};

struct Layer {
    tegra::Mpeg4Picture picture;
    unsigned resolution = 0;
};

Layer parse_layer(Bits bits)
{
    Layer layer;
    auto &picture = layer.picture;
    bits.read(1); // Random access flag.
    bits.read(8); // Video object type.
    unsigned version = 1;
    if (bits.read(1)) {
        version = bits.read(4);
        bits.read(3); // Layer priority.
    }
    if (bits.read(4) == 15)
        bits.read(16); // Extended aspect ratio.
    if (bits.read(1)) {
        if (bits.read(2) != 1)
            throw std::invalid_argument("expected MPEG-4 4:2:0 sampling");
        bits.read(1); // Low delay.
        if (bits.read(1)) {
            bits.read(15); bits.marker();
            bits.read(15); bits.marker();
            bits.read(15); bits.marker();
            bits.read(14); bits.marker();
            bits.read(15); bits.marker();
        }
    }
    if (bits.read(2))
        throw std::invalid_argument("expected a rectangular MPEG-4 layer");
    bits.marker();
    layer.resolution = bits.read(16);
    bits.marker();
    picture.time_resolution = layer.resolution;
    picture.time_bits = tegra::mpeg4_time_bits(layer.resolution);
    if (bits.read(1))
        bits.read(picture.time_bits); // Fixed VOP increment.
    bits.marker();
    picture.width = bits.read(13);
    bits.marker();
    picture.height = bits.read(13);
    bits.marker();
    picture.interlaced = bits.read(1);
    const bool obmc_disabled = bits.read(1);
    if (!obmc_disabled || bits.read(version == 1 ? 1 : 2) || bits.read(1))
        throw std::invalid_argument("unsupported OBMC, sprite or non-8-bit MPEG-4 layer");
    picture.matrix_quantization = bits.read(1);
    if (picture.matrix_quantization) {
        picture.intra = bits.read(1) ? bits.matrix() : default_intra;
        picture.non_intra = bits.read(1) ? bits.matrix() : default_non_intra;
    } else {
        picture.intra.fill(16);
        picture.non_intra.fill(16);
    }
    if (version != 1)
        picture.quarter_sample = bits.read(1);
    if (!bits.read(1))
        throw std::invalid_argument("unsupported MPEG-4 complexity estimation");
    picture.resync_disabled = bits.read(1);
    if (bits.read(1))
        throw std::invalid_argument("unsupported MPEG-4 data partitioning");
    if (version != 1 && (bits.read(1) || bits.read(1)))
        throw std::invalid_argument("unsupported MPEG-4 new prediction or reduced resolution");
    if (bits.read(1))
        throw std::invalid_argument("unsupported MPEG-4 scalability");
    return layer;
}

struct Clock {
    std::uint64_t base = 0, prior_base = 0;
    std::optional<std::uint64_t> prior_anchor, last_anchor;

    void apply(tegra::Mpeg4Picture &picture, unsigned modulo, unsigned increment, unsigned resolution)
    {
        if (increment >= resolution)
            throw std::invalid_argument("MPEG-4 VOP increment exceeds its resolution");
        if (picture.type != 2) {
            prior_base = base;
            base += modulo;
            prior_anchor = last_anchor;
            last_anchor = base * resolution + increment;
            return;
        }
        const auto time = (prior_base + modulo) * resolution + increment;
        if (!last_anchor || !prior_anchor || time <= *prior_anchor || time >= *last_anchor ||
            *last_anchor - *prior_anchor > 65535)
            throw std::invalid_argument("MPEG-4 B-VOP lies outside its reference interval");
        picture.reference_distance = static_cast<unsigned>(*last_anchor - *prior_anchor);
        picture.past_distance = static_cast<unsigned>(time - *prior_anchor);
    }
};

tegra::Mpeg4Picture parse_picture(Bits bits, const Layer &layer, Clock &clock)
{
    auto picture = layer.picture;
    picture.type = bits.read(2);
    if (picture.type == 3)
        throw std::invalid_argument("unsupported MPEG-4 S-VOP");
    unsigned modulo = 0;
    while (bits.read(1)) {
        if (++modulo > 65535)
            throw std::invalid_argument("MPEG-4 time base exceeds the replay limit");
    }
    bits.marker();
    const auto increment = bits.read(picture.time_bits);
    bits.marker();
    if (!bits.read(1))
        throw std::invalid_argument("uncoded MPEG-4 VOP");
    if (picture.type == 1)
        picture.rounding = bits.read(1);
    bits.read(3); // Intra DC VLC threshold.
    if (picture.interlaced) {
        picture.top_field_first = bits.read(1);
        picture.alternate_scan = bits.read(1);
    }
    if (!bits.read(5))
        throw std::invalid_argument("zero MPEG-4 VOP quantizer");
    if (picture.type != 0)
        picture.forward_code = bits.read(3);
    if (picture.type == 2)
        picture.backward_code = bits.read(3);
    clock.apply(picture, modulo, increment, layer.resolution);
    return picture;
}

void write(const std::filesystem::path &path, const std::byte *data, std::size_t size)
{
    std::ofstream out(path, std::ios::binary);
    if (!out.write(reinterpret_cast<const char *>(data), size))
        throw std::runtime_error("could not write " + path.string());
}

template<class Picture>
void replay(const std::vector<std::byte> &data, std::size_t limit, Picture deliver)
{
    std::vector<std::size_t> starts;
    for (std::size_t i = 0; i + 3 < data.size(); ++i)
        if (data[i] == std::byte{0} && data[i+1] == std::byte{0} && data[i+2] == std::byte{1})
            starts.push_back(i);
    starts.push_back(data.size());
    std::optional<Layer> layer;
    Clock clock;
    std::size_t index = 0;
    for (std::size_t i = 0; i + 1 < starts.size(); ++i) {
        const auto *start = data.data() + starts[i];
        const auto size = starts[i + 1] - starts[i];
        if (size < 4)
            throw std::invalid_argument("overlapping MPEG-4 start codes");
        const auto code = std::to_integer<unsigned>(start[3]);
        if (code >= 0x20 && code <= 0x2f) {
            auto parsed = parse_layer(Bits(start + 4, size - 4));
            if (layer && (parsed.resolution != layer->resolution || parsed.picture.width != layer->picture.width ||
                          parsed.picture.height != layer->picture.height))
                clock = {};
            layer = parsed;
        } else if (code == 0xb6) {
            if (!layer)
                throw std::invalid_argument("MPEG-4 VOP has no layer header");
            const auto picture = parse_picture(Bits(start + 4, size - 4), *layer, clock);
            deliver(index++, picture, start, size);
            if (index == limit)
                return;
        } else if (code == 0xb1) {
            layer.reset();
            clock = {};
        }
    }
    if (!index)
        throw std::invalid_argument("no complete MPEG-4 VOPs");
}

} // namespace

int main(int argc, char **argv)
{
    try {
        const bool decode = (argc == 4 || argc == 5) && std::string(argv[1]) == "--decode";
        const bool first = decode && argc == 5 && std::string(argv[4]) == "--first";
        if ((!decode && argc != 3) || (argc == 5 && !first))
            throw std::invalid_argument("usage: tegra-mpeg4-setup INPUT.m4v NEW_OUTPUT_DIRECTORY | "
                                        "--decode DRM_NODE INPUT.m4v [--first]");
        const auto limit = first ? 1 : std::numeric_limits<std::size_t>::max();
        std::ifstream input(argv[decode ? 3 : 1], std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        if (size <= 0 || size > 128 * 1024 * 1024)
            throw std::invalid_argument("invalid MPEG-4 reference input size");
        std::vector<std::byte> data(static_cast<std::size_t>(size));
        input.seekg(0);
        if (!input.read(reinterpret_cast<char *>(data.data()), size))
            throw std::runtime_error("could not read MPEG-4 reference input");
        if (decode) {
            std::ifstream soc("/sys/devices/soc0/soc_id");
            unsigned id = 0;
            if (!(soc >> id) || id != 25)
                throw std::runtime_error("this probe requires Tegra194");
            tegra::tools::MpegPlayback playback(argv[2]);
            replay(data, limit, [&](auto, const auto &picture, const auto *vop, auto size) {
                playback.picture(picture.width, picture.height, picture.type + 1,
                    [&](auto &decoder, auto forward, auto backward) {
                        return decoder.decode(picture, vop, size, forward, backward);
                    });
            });
            playback.drain("MPEG-4 Part 2");
        } else {
            const std::filesystem::path out(argv[2]);
            if (!std::filesystem::create_directory(out))
                throw std::invalid_argument("MPEG-4 output directory already exists");
            tegra::Mpeg4FieldTiming timing;
            replay(data, limit, [&](auto index, const auto &picture, const auto *vop, auto size) {
                const auto stream = tegra::mpeg4_vop_stream(vop, size);
                const auto setup = tegra::mpeg4_picture_setup(timing.normalize(picture), stream.size(),
                                                             (picture.width + 63) & ~63U);
                const auto name = std::to_string(index);
                write(out / (name + ".setup"), setup.data(), setup.size());
                write(out / (name + ".stream"), stream.data(), stream.size());
            });
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
