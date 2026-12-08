#include "apple-mvhevc-fixture.hpp"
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
                                             const tegra::HevcRpsSyntax &rps = {})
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
        auto slice = tegra::parse_hevc_slice(annex_b, rps);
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
    sequence.rps.sps_count = 1;
    sequence.rps.resolved = {{-1, true}};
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
    const auto pictures = prepare_sequence(stream, sequence.rps);
    if (all_pictures) {
        decode_sequence(decoder, sequence, pictures, write_frame);
    } else {
        const auto first = decoder.decode_idr(sequence, pictures.front().annex_b);
        write_frame(first, 0);
        std::cout << "HEVC 4:4:4 " << depth << "-bit IDR " << first.intra_blocks << " intra blocks\n";
    }
}

void inspect_apple_multiview(const char *path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size <= 0 || size > static_cast<std::streamoff>(tegra::hevc_max_access_unit_bytes))
        throw std::runtime_error("invalid two-layer HEVC access unit size");
    std::vector<std::byte> stream(static_cast<std::size_t>(size));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char *>(stream.data()), size))
        throw std::runtime_error("could not read the two-layer HEVC access unit");

    // These values come from the Apple fixture's VPS, SPS and PPS trace.
    const tegra::HevcLayerSyntax enhancement{1, 1, true, false, false};
    const tegra::HevcListSyntax lists{{2, 1}, true, true};
    constexpr unsigned ctb_count = 1600, poc_bits = 11;
    const auto nals = prefixes(stream);
    unsigned next_layer = 0;
    for (std::size_t i = 0; i < nals.size(); ++i) {
        const auto payload = nals[i].position + nals[i].size;
        const auto end = i + 1 < nals.size() ? nals[i + 1].position : stream.size();
        if (end - payload < 2)
            throw std::runtime_error("truncated HEVC NAL header");
        const auto first = std::to_integer<unsigned>(stream[payload]);
        const auto second = std::to_integer<unsigned>(stream[payload + 1]);
        if (((first >> 1) & 63) >= 32)
            continue;
        const auto layer = ((first & 1) << 5) | (second >> 3);
        if (layer != next_layer || layer > 1)
            throw std::runtime_error("expected one base slice followed by one enhancement slice");
        std::vector<std::byte> annex_b{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
        annex_b.insert(annex_b.end(), stream.begin() + payload, stream.begin() + end);
        const auto parsed = tegra::parse_hevc_access_unit(annex_b, ctb_count, {}, 0, poc_bits, {}, false,
                                                        layer ? &lists : nullptr,
                                                        layer ? &enhancement : nullptr);
        const auto &slice = parsed.front();
        if (parsed.size() != 1 || slice.poc_lsb ||
            (layer && (!slice.cra || slice.type != tegra::HevcSliceType::p || !slice.inter_layer_prediction ||
                       slice.active[0] != 1 || !slice.short_term.empty() || !slice.long_term.empty())) ||
            (!layer && !slice.idr))
            throw std::runtime_error("access unit differs from the first Apple multiview reference pair");
        std::cout << "layer=" << layer << " nal=" << slice.nal_type << " poc=" << slice.poc_lsb
                  << " inter_layer=" << slice.inter_layer_prediction << " active_l0=" << slice.active[0]
                  << " temporal_rps_bits=" << slice.skip_bits << '\n';
        ++next_layer;
    }
    if (next_layer != 2)
        throw std::runtime_error("expected two HEVC VCL NAL units");
}


void run_apple_multiview(const char *node, const std::filesystem::path &fixture_directory,
                        const std::filesystem::path &references, std::string_view mode)
{
    using tegra::diagnostic::read_binary;
    const auto fixture = tegra::diagnostic::read_apple_pair(fixture_directory);
    const auto base_reference = read_binary(references / "base.p010");
    const auto dependent_reference = read_binary(references / "dependent.p010");
    const auto &sequence = fixture.sequences[0];
    const tegra::P010Layout linear{sequence.width, sequence.height, 2 * sequence.width};
    if (base_reference.size() != linear.size() || dependent_reference.size() != linear.size() ||
        base_reference == dependent_reference)
        throw std::invalid_argument("expected two distinct reference P010 frames of the coded size");

    const auto device = std::make_shared<tegra::DrmDevice>(node);
    tegra::NvdecHevc decoder(device, sequence.depth, sequence.width, sequence.height);
    tegra::Vic42 vic(device);
    auto readback = std::make_shared<tegra::GemBuffer>(device, linear.size(), tegra::GemBuffer::Usage::cpu_read);
    const auto verify = [&](const char *eye, const tegra::HevcDecoded &picture,
                            const std::vector<std::byte> &expected) {
        vic.detile_p010(picture.pixels, picture.layout, readback, linear);
        const auto mapped = readback->map_cpu(tegra::GemBuffer::CpuAccess::read);
        const auto difference = std::mismatch(expected.begin(), expected.end(), mapped.data());
        if (difference.first != expected.end())
            throw std::runtime_error(std::string(eye) + " P010 mismatch at byte " +
                                     std::to_string(difference.first - expected.begin()));
        std::cout << eye << " P010 matches all " << expected.size() << " bytes"
                  << ", intra=" << picture.intra_blocks << ", inter=" << picture.inter_blocks << std::endl;
    };

    if (mode == "base") {
        verify("Single-layer base", decoder.decode_idr(sequence, fixture.packets[0]), base_reference);
        return;
    }
    const auto first = decoder.decode_multiview_base(fixture.sequences, fixture.packets, fixture.layer, true);
    verify("Multiview base", first, base_reference);
    const auto second = decoder.decode_multiview_dependent();
    verify("Dependent eye", second, dependent_reference);
    if (mode == "sequence") {
        const std::array next_packets{read_binary(fixture_directory / "base-poc4.hevc"),
                                      read_binary(fixture_directory / "dependent-poc4.hevc")};
        const auto next_base = read_binary(references / "base-poc4.p010");
        const auto next_dependent = read_binary(references / "dependent-poc4.p010");
        if (next_base.size() != linear.size() || next_dependent.size() != linear.size() ||
            next_base == next_dependent)
            throw std::invalid_argument("expected two distinct reference frames at POC 4");
        const std::array<tegra::HevcPicture, 2> next_pictures{{
            {3, 4, false, false, true, {1}}, {4, 4, false, false, true, {2}}
        }};
        const auto base_p = decoder.decode_multiview_base(fixture.sequences, next_packets, fixture.layer,
                                                         true, next_pictures);
        verify("Multiview base POC 4", base_p, next_base);
        verify("Dependent eye POC 4", decoder.decode_multiview_dependent(), next_dependent);
    }
}

}  // namespace

int main(int argc, char **argv)
{
    try {
        if (argc == 6 && std::string_view(argv[1]) == "--run-apple-mvhevc") {
            const std::string_view mode = argv[2];
            if (mode != "base" && mode != "pair" && mode != "sequence")
                return 2;
            run_apple_multiview(argv[3], argv[4], argv[5], mode);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--inspect-apple-mvhevc") {
            inspect_apple_multiview(argv[2]);
            return 0;
        }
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
