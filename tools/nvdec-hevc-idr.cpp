#include "hevc_slice.hpp"
#include "nvdec_hevc.hpp"

#include <array>
#include <charconv>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>

namespace {

struct Nal {
    std::size_t position, size;
};

std::vector<Nal> prefixes(const std::vector<std::byte> &stream)
{
    std::vector<Nal> markers;
    for (std::size_t i = 0; i + 3 <= stream.size(); ++i) {
        if (stream[i] != std::byte{0} || stream[i + 1] != std::byte{0})
            continue;
        if (i + 4 <= stream.size() && stream[i + 2] == std::byte{0} && stream[i + 3] == std::byte{1}) {
            markers.push_back({i, 4});
            i += 3;
        } else if (stream[i + 2] == std::byte{1}) {
            markers.push_back({i, 3});
            i += 2;
        }
    }
    return markers;
}

void write_picture(tegra::Vic42 &vic, const tegra::HevcDecoded &decoded,
                   const std::shared_ptr<tegra::GemBuffer> &image, std::ofstream &output, int poc)
{
    if (decoded.layout.format == tegra::Pixel420::p012)
        vic.detile_p012(decoded.pixels, decoded.layout, image, {1280, 720, 2560});
    else if (decoded.layout.format == tegra::Pixel420::p010)
        vic.detile_p010(decoded.pixels, decoded.layout, image, {1280, 720, 2560});
    else
        vic.detile_420(decoded.pixels, decoded.layout, image, {1280, 720, 1280});
    const auto view = image->map_cpu();
    output.seekp(std::streamoff(poc) * image->size());
    output.write(reinterpret_cast<const char *>(view.data()), image->size());
    if (!output)
        throw std::runtime_error("could not save HEVC picture");
}

struct FixturePicture {
    std::vector<std::byte> annex_b;
    tegra::HevcSlice slice;
};

std::vector<FixturePicture> prepare_sequence(const std::vector<std::byte> &stream,
                                             const std::vector<tegra::HevcShortRef> &sps_refs = {})
{
    const auto nals = prefixes(stream);
    std::set<unsigned> pocs;
    std::vector<FixturePicture> pictures;
    for (std::size_t i = 0; i < nals.size(); ++i) {
        const auto payload = nals[i].position + nals[i].size;
        const auto end = i + 1 < nals.size() ? nals[i + 1].position : stream.size();
        if (payload >= end)
            throw std::runtime_error("HEVC Annex B input contains an empty NAL");
        if ((std::to_integer<unsigned>(stream[payload]) >> 1 & 63) >= 32)
            continue;
        std::vector<std::byte> annex_b{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
        annex_b.insert(annex_b.end(), stream.begin() + payload, stream.begin() + end);
        auto slice = tegra::parse_hevc_slice(annex_b, sps_refs, sps_refs.empty() ? 0 : 1);
        if (slice.idr != pictures.empty() || !pocs.insert(slice.poc_lsb).second)
            throw std::runtime_error("the standalone sequence fixture must have one IDR and unwrapped POCs");
        pictures.push_back({std::move(annex_b), std::move(slice)});
    }
    if (pocs.empty() || *pocs.rbegin() + 1 != pocs.size())
        throw std::runtime_error("HEVC fixture does not contain contiguous display POCs");
    return pictures;
}

template<class Writer>
void decode_sequence(tegra::NvdecHevc &decoder, const tegra::HevcSequence &sequence,
                     const std::vector<FixturePicture> &pictures, Writer write_frame)
{
    std::map<int, tegra::H264Slots::PictureId> retained;
    tegra::H264Slots::PictureId next_id = 1;
    for (const auto &frame : pictures) {
        const auto &slice = frame.slice;
        tegra::HevcPicture picture;
        picture.id = next_id++;
        picture.poc = slice.poc_lsb;
        picture.idr = slice.idr;
        picture.reference = slice.reference;
        std::map<int, tegra::H264Slots::PictureId> next_refs;
        for (const auto &ref : slice.short_term) {
            const int poc = picture.poc + ref.delta_poc;
            const auto existing = retained.find(poc);
            if (existing == retained.end())
                throw std::runtime_error("HEVC fixture references a retired or unknown POC");
            picture.references.push_back(existing->second);
            next_refs.emplace(poc, existing->second);
        }
        const auto decoded = decoder.decode(sequence, picture, frame.annex_b);
        write_frame(decoded, picture.poc);
        if (picture.reference)
            next_refs.emplace(picture.poc, picture.id);
        retained = std::move(next_refs);
        std::cout << "picture=" << picture.id << " poc=" << picture.poc
                  << " skip_bits=" << slice.skip_bits << " intra=" << decoded.intra_blocks
                  << " inter=" << decoded.inter_blocks << '\n';
    }
}

unsigned number(std::string_view text)
{
    unsigned value;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
        throw std::invalid_argument("invalid HEVC fixture geometry");
    return value;
}

void decode_sdk_rext(const std::shared_ptr<const tegra::DrmDevice> &device, const std::vector<std::byte> &stream,
                  unsigned depth, unsigned width, unsigned height, unsigned visible_width, unsigned visible_height,
                  const char *path, bool all_pictures)
{
    if ((depth != 8 && depth != 10) || !visible_width || !visible_height ||
        visible_width > width || visible_height > height)
        throw std::invalid_argument("invalid HEVC 4:4:4 fixture crop");
    tegra::HevcSequence sequence;
    sequence.width = width;
    sequence.height = height;
    sequence.depth = depth;
    sequence.chroma_format = 3;
    sequence.min_cb = 4;
    sequence.max_cb = 5;
    sequence.transform_depth_inter = sequence.transform_depth_intra = 3;
    sequence.temporal_mvp = sequence.smooth_intra = sequence.sign_data_hiding = false;
    sequence.weighted_pred = sequence.entropy_sync = false;
    sequence.amp = sequence.transform_skip = sequence.deblocking_control = true;
    sequence.qp_delta_depth = 0;
    sequence.sps_rps_count = 1;
    sequence.sps_refs = {{-1, true}};
    tegra::NvdecHevc decoder(device, depth, width, height, 3);
    const auto format = depth == 8 ? tegra::Pixel444::nv24 : tegra::Pixel444::p410;
    const unsigned row_bytes = visible_width * tegra::sample_bytes(format);
    const tegra::Linear444 layout{visible_width, visible_height, (row_bytes + 255) & ~255U,
                                  (2 * row_bytes + 255) & ~255U, format};
    auto image = std::make_shared<tegra::GemBuffer>(device, layout.size());
    tegra::Vic42 vic(device);
    std::ofstream output(path, std::ios::binary);
    const auto write_frame = [&](const tegra::HevcDecoded &decoded, int poc) {
        output.seekp(std::streamoff(poc) * 3 * row_bytes * visible_height);
        vic.detile_444(decoded.pixels, {}, *decoded.full_chroma, image, layout,
                       tegra::VicRect{0, 0, visible_width - 1, visible_height - 1});
        const auto map = image->map_cpu();
        for (unsigned y = 0; y < visible_height; ++y)
            output.write(reinterpret_cast<const char *>(map.data() + y * layout.stride), row_bytes);
        const auto uv_offset = layout.luma_size();
        for (unsigned y = 0; y < visible_height; ++y)
            output.write(reinterpret_cast<const char *>(map.data() + uv_offset + y * layout.chroma_stride),
                         2 * row_bytes);
        if (!output)
            throw std::runtime_error("could not write HEVC 4:4:4 output");
    };
    const auto pictures = prepare_sequence(stream, sequence.sps_refs);
    if (all_pictures) {
        decode_sequence(decoder, sequence, pictures, write_frame);
    } else {
        const auto first = decoder.decode_idr(sequence, pictures.front().annex_b);
        write_frame(first, 0);
        std::cout << "HEVC 4:4:4 " << depth << "-bit IDR " << first.intra_blocks << " intra blocks\n";
    }
}

}  // namespace

int main(int argc, char **argv)
{
    try {
        unsigned depth = 8;
        bool repeat = false, sequence = false, sdk_rext = false;
        std::array<unsigned, 4> geometry{};
        for (int i = 4; i < argc; ++i) {
            const std::string_view option = argv[i];
            if (option == "--main10")
                depth = 10;
            else if (option == "--main12")
                depth = 12;
            else if (option == "--repeat")
                repeat = true;
            else if (option == "--sequence")
                sequence = true;
            else if (option == "--sdk-rext" && i + 4 < argc) {
                sdk_rext = true;
                for (auto &value : geometry)
                    value = number(argv[++i]);
            } else
                return 2;
        }
        if (argc < 4 || (repeat && sequence)) {
            std::cerr << "usage: " << argv[0] << " RENDER_NODE INPUT.annexb OUTPUT [--main10|--main12] [--repeat|--sequence|--sdk-rext WIDTH HEIGHT VISIBLE_WIDTH VISIBLE_HEIGHT]\n";
            return 2;
        }
        std::ifstream input(argv[2], std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        constexpr auto max_input = 32 * 1024 * 1024;
        if (size <= 0 || size > max_input)
            throw std::runtime_error("invalid Main HEVC input size");
        std::vector<std::byte> stream(static_cast<std::size_t>(size));
        input.seekg(0);
        if (!input.read(reinterpret_cast<char *>(stream.data()), size))
            throw std::runtime_error("could not read Main HEVC input");

        const auto pictures = sequence && !sdk_rext ? prepare_sequence(stream) : std::vector<FixturePicture>{};
        auto device = std::make_shared<tegra::DrmDevice>(argv[1]);
        if (sdk_rext) {
            decode_sdk_rext(device, stream, depth, geometry[0], geometry[1], geometry[2], geometry[3], argv[3], sequence);
            return 0;
        }
        tegra::HevcSequence parameters;
        parameters.depth = depth;
        tegra::NvdecHevc decoder(device, parameters.depth);
        const auto bytes = (depth == 8 ? 1 : 2) * 1280 * 720 * 3 / 2;
        auto image = std::make_shared<tegra::GemBuffer>(device, bytes);
        tegra::Vic42 vic(device);
        std::ofstream output(argv[3], std::ios::binary);
        if (sequence) {
            decode_sequence(decoder, parameters, pictures, [&](const auto &decoded, int poc) {
                write_picture(vic, decoded, image, output, poc);
            });
        } else {
            const auto first = decoder.decode_idr(parameters, stream);
            const auto decoded = repeat ? decoder.decode_idr(parameters, stream) : first;
            if (repeat && decoded.pixels == first.pixels)
                throw std::runtime_error("HEVC workspace reuse overwrote a retained picture");
            write_picture(vic, decoded, image, output, 0);
            std::cout << "HEVC " << parameters.depth << "-bit IDR verified "
                      << decoded.intra_blocks << " intra blocks\n";
        }
        output.close();
        if (!output)
            throw std::runtime_error("could not close NVDEC output");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
