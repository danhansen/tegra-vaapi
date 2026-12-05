#include "nvdec_h264.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

std::vector<unsigned char> read_file(const char *path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error(std::string("could not read ") + path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::vector<tegra::H264SliceStream> fixture_pictures(const std::vector<unsigned char> &annex_b)
{
    std::vector<tegra::H264SliceStream> pictures;
    std::size_t nal = 0;
    bool have_nal = false;
    const auto append = [&](std::size_t end) {
        if (!have_nal || nal >= end)
            return;
        const unsigned type = annex_b[nal] & 31;
        if (type != 1 && type != 5)
            return;
        // The qualified reference fixtures have exactly one slice per picture.
        tegra::H264Slices picture(4 * 1024 * 1024, 255);
        picture.append(tegra::SlicePiece::complete,
                       reinterpret_cast<const std::byte *>(annex_b.data()),
                       annex_b.size(), nal, end - nal);
        pictures.push_back(picture.finish());
    };
    std::size_t zero_run = 0;
    for (std::size_t index = 0; index < annex_b.size(); ++index) {
        const auto byte = annex_b[index];
        if (byte == 1 && zero_run >= 2) {
            append(index - zero_run);
            nal = index + 1;
            have_nal = true;
        }
        zero_run = byte == 0 ? zero_run + 1 : 0;
    }
    append(annex_b.size() - zero_run);
    return pictures;
}

tegra::H264Controls fixture_parameters(std::string_view profile, const tegra::H264SliceStream &stream)
{
    tegra::H264Controls parameters;
    parameters.ref_l0_minus1 = 2;
    parameters.initial_qp_minus26 = -8;
    parameters.chroma_qp_offset = parameters.second_chroma_qp_offset = -2;
    std::size_t expected = 38373;
    if (profile == "main" || profile == "high") {
        parameters.cabac = true;
        parameters.poc_type = 0;
        parameters.log2_poc_minus4 = 2;
        parameters.weighted_pred = true;
        parameters.weighted_bipred = 2;
        parameters.transform8x8 = profile == "high";
        expected = profile == "high" ? 33809 : 33877;
    } else if (profile != "baseline") {
        throw std::invalid_argument("expected baseline, main, or high fixture profile");
    }
    if (stream.offsets.size() != 2 || stream.bytes.size() != expected)
        throw std::runtime_error("IDR fixture does not match the selected profile");
    return parameters;
}

constexpr tegra::Nv12Layout fixture_layout{1280, 720, 1280};

std::vector<unsigned char> detile(const std::shared_ptr<tegra::DrmDevice> &device,
                                  tegra::Vic42 &vic, const tegra::NvdecH264Result &decoded)
{
    auto linear = std::make_shared<tegra::GemBuffer>(device, fixture_layout.size());
    vic.detile_420(decoded.pixels, decoded.layout, linear, fixture_layout);
    const auto map = linear->map_cpu();
    const auto *begin = reinterpret_cast<const unsigned char *>(map.data());
    return {begin, begin + fixture_layout.size()};
}

tegra::H264Picture next_picture(std::istream &metadata, tegra::H264Controls parameters,
                                 const std::map<int, std::shared_ptr<tegra::GemBuffer>> &surfaces,
                                 unsigned index)
{
    tegra::H264Picture picture;
    picture.controls = parameters;
    unsigned reference = 0, count = 0;
    if (!(metadata >> picture.frame_number >> picture.top_order >> picture.bottom_order
                   >> reference >> count) || reference > 1 || count > 16 || picture.top_order < 0)
        throw std::runtime_error("invalid picture metadata");
    picture.reference = reference != 0;
    picture.idr = index == 0;
    picture.id = 1U + static_cast<unsigned>(picture.top_order);
    for (unsigned ref_index = 0; ref_index < count; ++ref_index) {
        tegra::H264Reference ref{};
        unsigned long_term = 0;
        if (!(metadata >> ref.frame_index >> ref.top_order >> ref.bottom_order >> long_term) ||
            long_term > 1 || ref.top_order < 0)
            throw std::runtime_error("invalid reference metadata");
        ref.id = 1U + static_cast<unsigned>(ref.top_order);
        ref.long_term = long_term != 0;
        const auto backing = surfaces.find(ref.top_order);
        if (backing == surfaces.end())
            throw std::runtime_error("fixture references a picture that has not decoded");
        ref.pixels = backing->second;
        picture.refs.push_back(std::move(ref));
    }
    return picture;
}

std::vector<unsigned char> decode_fixture(const std::shared_ptr<tegra::DrmDevice> &device,
                                         const std::vector<tegra::H264SliceStream> &streams,
                                         tegra::H264Controls controls, std::istream *metadata, unsigned max_references)
{
    tegra::NvdecH264 decoder(device, max_references);
    tegra::Vic42 vic(device);
    std::map<int, std::shared_ptr<tegra::GemBuffer>> surfaces;
    std::map<int, std::vector<unsigned char>> presentation;
    const bool delayed_display = std::getenv("TEGRA_H264_PREVIOUS_DISPLAY") != nullptr;
    tegra::NvdecH264Result previous{};
    int previous_order = 0;
    for (unsigned index = 0; index < streams.size(); ++index) {
        tegra::H264Picture picture;
        picture.controls = controls;
        if (metadata)
            picture = next_picture(*metadata, controls, surfaces, index);
        for (auto it = surfaces.begin(); it != surfaces.end();) {
            const bool retained = std::any_of(picture.refs.begin(), picture.refs.end(),
                [&](const tegra::H264Reference &ref) { return ref.top_order == it->first; });
            if (retained)
                ++it;
            else
                it = surfaces.erase(it);
        }
        tegra::H264SetupObserver observer;
        if (const char *directory = std::getenv("TEGRA_H264_SETUP_DIR")) {
            observer = [&, directory](const tegra::H264Setup &setup) {
                const auto path = std::filesystem::path(directory) /
                    ("poc-" + std::to_string(picture.top_order) + ".setup");
                std::ofstream stream(path, std::ios::binary);
                stream.write(reinterpret_cast<const char *>(setup.data()), setup.size());
                stream.close();
                if (!stream)
                    throw std::runtime_error("could not save the direct firmware setup");
            };
        }
        if (delayed_display)
            picture.previous_display = previous.pixels;
        const auto decoded = decoder.decode(streams[index], picture, observer);
        std::printf("NVDEC picture %u POC %d completed %u macroblocks with no reported errors\n",
                    index, picture.top_order, decoded.macroblocks);
        if (picture.reference && !surfaces.emplace(picture.top_order, decoded.pixels).second)
            throw std::runtime_error("duplicate fixture reference picture order");
        if (!delayed_display) {
            if (!presentation.emplace(picture.top_order, detile(device, vic, decoded)).second)
                throw std::runtime_error("duplicate fixture output picture order");
        } else {
            if (previous.pixels &&
                !presentation.emplace(previous_order, detile(device, vic, previous)).second)
                throw std::runtime_error("duplicate fixture output picture order");
            previous = decoded;
            previous_order = picture.top_order;
        }
    }
    if (previous.pixels &&
        !presentation.emplace(previous_order, detile(device, vic, previous)).second)
        throw std::runtime_error("duplicate last fixture picture order");
    std::vector<unsigned char> frames;
    frames.reserve(streams.size() * fixture_layout.size());
    for (const auto &output : presentation)
        frames.insert(frames.end(), output.second.begin(), output.second.end());
    return frames;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 5 || argc > 7) {
        std::fprintf(stderr, "usage: %s PROFILE IDR_ANNEX_B SOFTWARE_NV12 DIRECT_NV12 [PICTURE_PLAN [DRM_NODE]]\n", argv[0]);
        return 2;
    }
    try {
        std::ifstream soc_id("/sys/devices/soc0/soc_id");
        unsigned soc = 0;
        if (!(soc_id >> soc) || soc != 25)
            throw std::runtime_error("this probe requires Tegra194");

        const auto streams = fixture_pictures(read_file(argv[2]));
        const auto expected = read_file(argv[3]);
        if (streams.empty() || expected.size() != fixture_layout.size() * streams.size() ||
            (argc == 5 && streams.size() != 1) || streams.size() > 12)
            throw std::runtime_error("unexpected fixture frame count or NV12 reference size");
        const auto parameters = fixture_parameters(argv[1], streams.front());
        std::ifstream metadata;
        if (argc >= 6) {
            metadata.open(argv[5]);
            if (!metadata)
                throw std::runtime_error("could not open the fixture picture plan");
        }
        auto device = std::make_shared<tegra::DrmDevice>(argc == 7 ? argv[6] : "/dev/dri/renderD128");
        const auto actual = decode_fixture(device, streams, parameters,
                                           metadata.is_open() ? &metadata : nullptr,
                                           metadata.is_open() ? (std::string_view(argv[1]) == "baseline" ? 3 : 4) : 0);
        std::ofstream output(argv[4], std::ios::binary);
        output.write(reinterpret_cast<const char *>(actual.data()), expected.size());
        output.close();
        if (!output)
            throw std::runtime_error("could not save the direct NV12 picture");

        unsigned differences[3]{};
        for (std::size_t index = 0; index < expected.size(); ++index) {
            if (actual[index] != expected[index]) {
                const auto frame_offset = index % fixture_layout.size();
                const unsigned plane = frame_offset < fixture_layout.stride * fixture_layout.height
                    ? 0 : 1 + (frame_offset & 1);
                ++differences[plane];
            }
        }
        std::printf("NV12 comparison: Y=%u U=%u V=%u differing samples\n",
                    differences[0], differences[1], differences[2]);
        return (differences[0] || differences[1] || differences[2]) ? 1 : 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
