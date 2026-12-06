#include "mpeg-playback.hpp"

#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using tegra::Mpeg2Matrix;

// The MPEG-2 default intra matrix is specified in raster order.
constexpr Mpeg2Matrix default_intra{
    8,16,19,22,26,27,29,34, 16,16,22,24,27,29,34,37,
    19,22,26,27,29,34,34,38, 22,22,26,27,29,34,37,40,
    22,26,27,29,32,35,40,48, 26,27,29,32,35,40,48,58,
    26,27,29,34,38,46,56,69, 27,29,35,38,46,56,69,83,
};

class Bits {
public:
    Bits(const std::byte *data, size_t size) : data_(data), size_(size) {}

    unsigned read(unsigned count)
    {
        unsigned value = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (position_ / 8 >= size_)
                throw std::invalid_argument("truncated MPEG-2 header");
            value = value * 2 + ((std::to_integer<unsigned>(data_[position_ / 8]) >> (7 - position_ % 8)) & 1);
            ++position_;
        }
        return value;
    }

    Mpeg2Matrix matrix()
    {
        Mpeg2Matrix scanned{};
        for (auto &weight : scanned)
            weight = static_cast<uint8_t>(read(8));
        return tegra::mpeg2_matrix_to_raster(scanned);
    }

private:
    const std::byte *data_;
    size_t size_, position_ = 0;
};

std::vector<size_t> start_codes(const std::vector<std::byte> &data)
{
    std::vector<size_t> positions;
    for (size_t pos = 0; pos + 3 < data.size(); ++pos)
        if (data[pos] == std::byte{0} && data[pos + 1] == std::byte{0} && data[pos + 2] == std::byte{1})
            positions.push_back(pos);
    positions.push_back(data.size());
    return positions;
}

void write(const std::filesystem::path &path, const std::byte *bytes, size_t count)
{
    std::ofstream out(path, std::ios::binary);
    if (!out.write(reinterpret_cast<const char *>(bytes), count))
        throw std::runtime_error("could not write " + path.string());
}

template<class Picture>
void replay(const std::vector<std::byte> &data, tegra::MpegVersion version, std::size_t limit, Picture &&deliver)
{
    tegra::Mpeg2Picture picture;
    picture.version = version;
    const bool mpeg1 = version == tegra::MpegVersion::mpeg1;
    std::vector<tegra::Mpeg2SliceView> slices;
    bool sequence_header = false, sequence_extension = false;
    bool picture_open = false, picture_header_ready = false;
    size_t index = 0, frames = 0;
    bool first_field = false;
    unsigned temporal_reference = 0;
    const auto finish = [&] {
        if (!picture_open)
            return;
        if (!picture_header_ready || slices.empty())
            throw std::invalid_argument("incomplete MPEG-2 picture");
        const auto stream = tegra::mpeg2_slice_stream(slices);
        deliver(index++, picture, stream, temporal_reference);
        if (picture.structure == tegra::Mpeg2Structure::frame || first_field)
            ++frames;
        first_field = picture.structure != tegra::Mpeg2Structure::frame && !first_field;
        slices.clear();
        picture_open = false;
    };

    const auto positions = start_codes(data);
    for (size_t i = 0; i + 1 < positions.size(); ++i) {
        const auto start = positions[i];
        const auto *bytes = data.data() + start;
        const auto length = positions[i + 1] - start;
        if (length < 4)
            throw std::invalid_argument("overlapping MPEG-2 start codes");
        const auto code = std::to_integer<unsigned>(bytes[3]);
        Bits bits(bytes + 4, length - 4);
        if (code == 0 || code == 0xb3 || code == 0xb7) {
            finish();
            if (frames == limit)
                return;
        }
        if (code == 0xb3) {
            sequence_header = true;
            sequence_extension = false;
            picture.width = bits.read(12);
            picture.height = bits.read(12);
            bits.read(32); // Aspect ratio, frame rate, bitrate, marker and VBV prefix.
            bits.read(6);  // Remaining VBV bits and the constrained-parameters flag.
            picture.intra = bits.read(1) ? bits.matrix() : default_intra;
            picture.non_intra.fill(16);
            if (bits.read(1))
                picture.non_intra = bits.matrix();
        } else if (code == 0xb7) {
            sequence_header = sequence_extension = false;
        } else if (code == 0) {
            if (!sequence_header || (!mpeg1 && !sequence_extension))
                throw std::invalid_argument("expected a sequence header before an MPEG picture");
            picture_open = true;
            picture_header_ready = false;
            temporal_reference = bits.read(10);
            picture.type = bits.read(3);
            if (mpeg1) {
                bits.read(16); // VBV delay.
                if (picture.type == 2 || picture.type == 3) {
                    picture.full_pel[0] = bits.read(1);
                    picture.f_code[0] = picture.f_code[1] = bits.read(3);
                }
                if (picture.type == 3) {
                    picture.full_pel[1] = bits.read(1);
                    picture.f_code[2] = picture.f_code[3] = bits.read(3);
                }
                picture_header_ready = true; // In MPEG-1 these fields are in the picture header.
            }
        } else if (code == 0xb5) {
            if (mpeg1)
                throw std::invalid_argument("unexpected MPEG-2 extension in MPEG-1 input");
            const auto extension = bits.read(4);
            if (extension == 1) {
                if (!sequence_header || sequence_extension || picture_open)
                    throw std::invalid_argument("unexpected MPEG-2 sequence extension");
                bits.read(8); // Profile and level.
                sequence_extension = true;
                bits.read(1); // Progressive sequence.
                if (bits.read(2) != 1)
                    throw std::invalid_argument("only 4:2:0 MPEG-2 is supported");
                picture.width |= bits.read(2) << 12;
                picture.height |= bits.read(2) << 12;
            } else if (extension == 8) {
                if (!picture_open || picture_header_ready)
                    throw std::invalid_argument("unexpected MPEG-2 picture coding extension");
                for (auto &code : picture.f_code)
                    code = bits.read(4);
                picture.intra_dc_precision = bits.read(2);
                const auto structure = bits.read(2);
                if (!structure)
                    throw std::invalid_argument("invalid MPEG-2 picture structure");
                picture.structure = static_cast<tegra::Mpeg2Structure>(structure);
                picture.top_field_first = bits.read(1);
                picture.frame_pred_frame_dct = bits.read(1);
                picture.concealment_motion_vectors = bits.read(1);
                picture.q_scale_type = bits.read(1);
                picture.intra_vlc_format = bits.read(1);
                picture.alternate_scan = bits.read(1);
                bits.read(2); // Repeat-first-field and chroma 4:2:0 type.
                bits.read(1); // Progressive frame.
                picture_header_ready = true;
            } else if (extension == 3) {
                throw std::invalid_argument("MPEG-2 quantization matrix extension requires a separate reference");
            }
        } else if (code >= 1 && code <= 0xaf) {
            if (!picture_open || !picture_header_ready)
                throw std::invalid_argument("MPEG-2 slice without an active picture");
            slices.push_back({bytes, length});
        }
    }
    finish();
    if (!index)
        throw std::invalid_argument("no complete MPEG-2 pictures");
}

} // namespace

int main(int argc, char **argv)
{
    try {
        auto version = tegra::MpegVersion::mpeg2;
        if (argc > 1 && std::string(argv[1]) == "--mpeg1") {
            version = tegra::MpegVersion::mpeg1;
            ++argv;
            --argc;
        }
        const bool decode = (argc == 4 || argc == 5) && std::string(argv[1]) == "--decode";
        const bool first = decode && argc == 5 && std::string(argv[4]) == "--first";
        if ((!decode && argc != 3) || (argc == 5 && !first))
            throw std::invalid_argument("usage: tegra-mpeg2-setup [--mpeg1] INPUT OUTPUT_DIRECTORY | "
                                        "--decode DRM_NODE INPUT [--first]");
        const auto limit = first ? 1 : std::numeric_limits<std::size_t>::max();
        std::ifstream input(argv[decode ? 3 : 1], std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        if (size <= 0 || size > 128 * 1024 * 1024)
            throw std::invalid_argument("invalid MPEG-2 reference file size");
        std::vector<std::byte> data(static_cast<size_t>(size));
        input.seekg(0);
        if (!input.read(reinterpret_cast<char *>(data.data()), size))
            throw std::runtime_error("could not read MPEG-2 reference file");
        if (decode) {
            std::ifstream soc("/sys/devices/soc0/soc_id");
            unsigned id = 0;
            if (!(soc >> id) || id != 25)
                throw std::runtime_error("this probe requires Tegra194");
            tegra::tools::MpegPlayback playback(argv[2]);
            std::optional<std::pair<tegra::Mpeg2Picture, tegra::Mpeg2SliceStream>> pending;
            unsigned pending_reference = 0;
            replay(data, version, limit, [&](auto, const auto &picture, const auto &stream, unsigned temporal_reference) {
                if (pending) {
                    if (pending_reference != temporal_reference)
                        throw std::invalid_argument("MPEG-2 field pair has different temporal references");
                    const auto &[first_picture, first_stream] = *pending;
                    playback.picture(picture.width, picture.height, first_picture.type,
                        [&](auto &decoder, auto forward, auto backward) {
                            return decoder.decode_fields(first_picture, first_stream, picture, stream, forward, backward);
                        });
                    pending.reset();
                } else if (picture.structure != tegra::Mpeg2Structure::frame) {
                    pending.emplace(picture, stream);
                    pending_reference = temporal_reference;
                } else {
                    playback.picture(picture.width, picture.height, picture.type,
                        [&](auto &decoder, auto forward, auto backward) {
                            return decoder.decode(picture, stream, forward, backward);
                        });
                }
            });
            if (pending)
                throw std::invalid_argument("missing second MPEG-2 field");
            playback.drain(version == tegra::MpegVersion::mpeg1 ? "MPEG-1" : "MPEG-2");
        } else {
            const std::filesystem::path output(argv[2]);
            if (!std::filesystem::create_directory(output))
                throw std::invalid_argument("MPEG-2 output directory already exists");
            replay(data, version, limit, [&](auto index, const auto &picture, const auto &stream, unsigned) {
                if (picture.structure != tegra::Mpeg2Structure::frame)
                    throw std::invalid_argument("use --decode to replay paired field pictures");
                const auto setup = tegra::mpeg2_picture_setup(picture, stream, (picture.width + 63) & ~63U);
                const auto name = std::to_string(index);
                write(output / (name + ".setup"), setup.data(), setup.size());
                write(output / (name + ".stream"), stream.bytes.data(), stream.bytes.size());
                std::vector<std::byte> offsets;
                for (auto offset : stream.offsets)
                    for (unsigned i = 0; i < 4; ++i)
                        offsets.push_back(static_cast<std::byte>(offset >> (8 * i)));
                write(output / (name + ".slices"), offsets.data(), offsets.size());
            });
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
