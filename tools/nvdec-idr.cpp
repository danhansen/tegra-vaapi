#include "h264-mvc-fixture.hpp"
#include "nvdec_h264.hpp"
#include "nvenc_h264.hpp"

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

using tegra::tools::fixture_pictures;
using tegra::tools::read_file;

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

std::vector<unsigned char> detile(tegra::Vic42 &vic, const tegra::NvdecH264Result &decoded,
                                  const std::shared_ptr<tegra::GemBuffer> &linear,
                                  tegra::Nv12Layout layout = fixture_layout)
{
    vic.detile_420(decoded.pixels, decoded.layout, linear, layout);
    const auto map = linear->map_cpu();
    const auto *begin = reinterpret_cast<const unsigned char *>(map.data());
    return {begin, begin + layout.size()};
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

class RetileCheck {
public:
    RetileCheck(const std::shared_ptr<tegra::DrmDevice> &device, bool scale)
        : output_(scale ? tegra::Nv12Layout{854, 480, 1024} : fixture_layout),
          layout_(tegra::NvencH264::input_layout(output_.width, output_.height)),
          scaled_(scale ? std::make_shared<tegra::GemBuffer>(device, output_.size()) : nullptr),
          reference_(allocate(device)), retiled_(allocate(device)),
          readback_(std::make_shared<tegra::GemBuffer>(device, output_.size(), tegra::GemBuffer::Usage::cpu_read)) {}

    void compare(tegra::Vic42 &vic, const tegra::NvdecH264Result &decoded,
                 const std::shared_ptr<tegra::GemBuffer> &linear)
    {
        const auto clear = [&](const std::shared_ptr<tegra::GemBuffer> &buffer) {
            auto pixels = buffer->map_cpu(tegra::GemBuffer::CpuAccess::write);
            std::fill_n(pixels.data(), layout_.uv_offset, std::byte{16});
            std::fill_n(pixels.data() + layout_.uv_offset, buffer->size() - layout_.uv_offset, std::byte{128});
            pixels.finish();
        };
        clear(reference_);
        clear(retiled_);
        const tegra::VicRect source_region{0, 0, fixture_layout.width - 1, fixture_layout.height - 1};
        if (scaled_)
            vic.detile_420(decoded.pixels, decoded.layout, scaled_, output_, source_region);
        const auto &staged = scaled_ ? scaled_ : linear;
        vic.tile_420(staged, output_, reference_, layout_);
        vic.blit_tiled_nv12(decoded.pixels, decoded.layout, retiled_, layout_, source_region);
        auto expected = reference_->map_cpu(tegra::GemBuffer::CpuAccess::read);
        auto actual = retiled_->map_cpu(tegra::GemBuffer::CpuAccess::read);
        const auto mismatch = std::mismatch(expected.data(), expected.data() + reference_->size(), actual.data());
        if (mismatch.first != expected.data() + reference_->size())
            throw std::runtime_error("fused VIC output differs from staged NVENC input at byte " +
                                     std::to_string(mismatch.first - expected.data()));
        actual.finish();
        expected.finish();

        vic.detile_420(retiled_, layout_, readback_, output_);
        auto original = staged->map_cpu(tegra::GemBuffer::CpuAccess::read);
        auto check = readback_->map_cpu(tegra::GemBuffer::CpuAccess::read);
        for (unsigned plane = 0; plane < 2; ++plane)
            for (unsigned row = 0; row < (output_.height >> plane); ++row) {
                const auto offset = (plane ? output_.uv_offset() : 0) + row * output_.stride;
                if (!std::equal(original.data() + offset, original.data() + offset + output_.width,
                                check.data() + offset))
                    throw std::runtime_error("fused VIC readback differs from staged NV12");
            }
        check.finish();
        original.finish();
    }
    void report(std::size_t pictures) const
    {
        std::printf("Fused and staged VIC inputs matched the %ux%u NVENC tiled allocation for %zu pictures\n",
                    output_.width, output_.height, pictures);
    }

private:
    std::shared_ptr<tegra::GemBuffer> allocate(const std::shared_ptr<tegra::DrmDevice> &device) const
    {
        return std::make_shared<tegra::GemBuffer>(device, tegra::NvencH264::reconstruction_size(layout_),
                                                  tegra::GemBuffer::Usage::cpu_read);
    }

    const tegra::Nv12Layout output_;
    const tegra::BlockLinear420 layout_;
    const std::shared_ptr<tegra::GemBuffer> scaled_, reference_, retiled_, readback_;
};

std::vector<unsigned char> decode_fixture(const std::shared_ptr<tegra::DrmDevice> &device,
                                         const std::vector<tegra::H264SliceStream> &streams,
                                         tegra::H264Controls controls, std::istream *metadata, unsigned max_references, bool early_vic, std::string_view check_retile)
{
    tegra::NvdecH264 decoder(device, max_references, fixture_layout.width, fixture_layout.height);
    tegra::Vic42 vic(device);
    const auto linear = std::make_shared<tegra::GemBuffer>(device, fixture_layout.size());
    std::map<int, std::shared_ptr<tegra::GemBuffer>> surfaces;
    std::map<int, std::vector<unsigned char>> presentation;
    unsigned pending_count = 0;
    std::optional<RetileCheck> retile;
    if (!check_retile.empty()) {
        if (check_retile != "1" && check_retile != "scale")
            throw std::invalid_argument("TEGRA_H264_CHECK_RETILE must be 1 or scale");
        retile.emplace(device, check_retile == "scale");
    }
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
        tegra::H264MotionObserver motion;
        if (const char *path = std::getenv("TEGRA_H264_MOTION_FILE"); path && index == 1) {
            motion = [path](const std::byte *buffer, std::size_t size) {
                std::ofstream stream(path, std::ios::binary);
                stream.write(reinterpret_cast<const char *>(buffer), size);
                stream.close();
                if (!stream)
                    throw std::runtime_error("could not save direct colocated motion data");
            };
        }
        bool pending = false;
        tegra::H264EarlyDetileSelector select_detile;
        if (early_vic)
            select_detile = [&] { return tegra::H264EarlyDetile{vic, linear, fixture_layout, &pending, {}}; };
        const auto decoded = decoder.decode(streams[index], picture, observer, motion, select_detile);
        pending_count += pending;
        std::printf("NVDEC picture %u POC %d completed %u macroblocks with no reported errors\n",
                    index, picture.top_order, decoded.macroblocks);
        if (picture.reference && !surfaces.emplace(picture.top_order, decoded.pixels).second)
            throw std::runtime_error("duplicate fixture reference picture order");
        if (!early_vic) {
            if (!presentation.emplace(picture.top_order, detile(vic, decoded, linear)).second)
                throw std::runtime_error("duplicate fixture output picture order");
        } else {
            auto map = linear->map_cpu(tegra::GemBuffer::CpuAccess::read);
            const auto *begin = reinterpret_cast<const unsigned char *>(map.data());
            if (!presentation.try_emplace(picture.top_order, begin, begin + fixture_layout.size()).second)
                throw std::runtime_error("duplicate fixture output picture order");
            map.finish();
        }
        if (retile)
            retile->compare(vic, decoded, linear);
    }
    if (retile)
        retile->report(streams.size());
    if (early_vic)
        std::printf("VIC enqueued while NVDEC remained pending for %u/%zu pictures\n",
                    pending_count, streams.size());
    std::vector<unsigned char> frames;
    frames.reserve(streams.size() * fixture_layout.size());
    for (const auto &output : presentation)
        frames.insert(frames.end(), output.second.begin(), output.second.end());
    return frames;
}

constexpr tegra::Nv12Layout paff_layout{320, 256, 512};

std::vector<unsigned char> decode_paff(const std::shared_ptr<tegra::DrmDevice> &device,
                                      const std::vector<tegra::H264SliceStream> &streams,
                                      std::istream &plan)
{
    tegra::NvdecH264 decoder(device, 2, paff_layout.width, paff_layout.height, false);
    tegra::Vic42 vic(device);
    const auto linear = std::make_shared<tegra::GemBuffer>(device, paff_layout.size());
    std::map<unsigned, std::shared_ptr<tegra::GemBuffer>> surfaces;
    std::map<int, std::vector<unsigned char>> presentation;
    const auto read_field = [&] {
        tegra::H264Picture picture;
        picture.controls.frame_mbs_only = false;
        picture.controls.cabac = true;
        picture.controls.poc_type = 0;
        picture.controls.log2_poc_minus4 = 1;
        picture.controls.ref_l0_minus1 = picture.controls.ref_l1_minus1 = 3;
        picture.controls.deblock_control = false;
        picture.controls.bottom_field_order_in_frame = true;
        picture.controls.transform8x8 = true;
        unsigned idr = 0, reference = 0, count = 0;
        if (!(plan >> picture.id >> picture.field >> idr >> reference >> picture.frame_number
                   >> picture.top_order >> picture.bottom_order >> count) ||
            idr > 1 || reference > 1 || count > 16)
            throw std::invalid_argument("invalid PAFF field plan");
        picture.idr = idr;
        picture.reference = reference;
        for (unsigned index = 0; index < count; ++index) {
            tegra::H264Reference ref{};
            unsigned long_term = 0, field_coded = 0;
            if (!(plan >> ref.id >> ref.frame_index >> ref.top_order >> ref.bottom_order >>
                          long_term >> ref.fields >> field_coded) || long_term > 1 || field_coded > 1)
                throw std::invalid_argument("invalid PAFF reference plan");
            ref.long_term = long_term;
            ref.field_coded = field_coded;
            if (ref.id != picture.id)
                ref.pixels = surfaces.at(ref.id);
            picture.refs.push_back(std::move(ref));
        }
        return picture;
    };
    for (unsigned index = 0; index < streams.size(); index += 2) {
        const auto first = read_field();
        const auto second = read_field();
        const auto decoded = decoder.decode_fields(streams[index], first, streams[index + 1], second);
        if (first.reference || second.reference)
            surfaces.emplace(first.id, decoded.pixels);
        const auto pixels = detile(vic, decoded, linear, paff_layout);
        std::vector<unsigned char> compact;
        compact.reserve(paff_layout.width * paff_layout.height * 3 / 2);
        for (unsigned row = 0; row < paff_layout.height * 3 / 2; ++row) {
            const auto begin = pixels.begin() + row * paff_layout.stride;
            compact.insert(compact.end(), begin, begin + paff_layout.width);
        }
        if (!presentation.emplace(std::min(second.top_order, second.bottom_order), std::move(compact)).second)
            throw std::invalid_argument("duplicate PAFF presentation order");
    }
    std::vector<unsigned char> output;
    for (const auto &frame : presentation)
        output.insert(output.end(), frame.second.begin(), frame.second.end());
    return output;
}

std::vector<unsigned char> decode_mvc(const std::shared_ptr<tegra::DrmDevice> &device,
                                     const std::vector<tegra::H264SliceStream> &streams,
                                     std::istream &plan)
{
    auto [pictures, last_use] = tegra::tools::read_mvc_plan(plan, streams.size());

    tegra::NvdecH264 decoder(device, 16, fixture_layout.width, fixture_layout.height, true, true);
    tegra::Vic42 vic(device);
    const auto linear = std::make_shared<tegra::GemBuffer>(device, fixture_layout.size());
    std::map<unsigned, std::shared_ptr<tegra::GemBuffer>> surfaces;
    std::array<std::map<int, std::vector<unsigned char>>, 2> views;
    for (unsigned index = 0; index < pictures.size(); ++index) {
        auto &picture = pictures[index];
        for (auto &ref : picture.refs)
            ref.pixels = surfaces.at(ref.id);
        const auto decoded = decoder.decode(streams[index], picture);
        if (last_use.count(picture.id))
            surfaces.emplace(picture.id, decoded.pixels);
        auto &output = views.at(picture.mvc->view_id);
        if (!output.emplace(picture.top_order, detile(vic, decoded, linear)).second)
            throw std::invalid_argument("duplicate MVC view presentation order");
        picture.refs.clear();
        for (auto it = surfaces.begin(); it != surfaces.end();) {
            if (last_use.at(it->first) == index)
                it = surfaces.erase(it);
            else
                ++it;
        }
    }
    std::vector<unsigned char> output;
    for (const auto &view : views)
        for (const auto &frame : view)
            output.insert(output.end(), frame.second.begin(), frame.second.end());
    return output;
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

        const std::string_view profile = argv[1];
        const auto streams = fixture_pictures(read_file(argv[2]), profile == "mvc");
        const auto expected = read_file(argv[3]);
        if (profile == "mvc") {
            if (argc < 6 || streams.size() != 24 || expected.size() != fixture_layout.size() * 24)
                throw std::invalid_argument("expected the 24-picture MVC fixture and its picture plan");
            std::ifstream plan(argv[5]);
            auto device = std::make_shared<tegra::DrmDevice>(argc == 7 ? argv[6] : "/dev/dri/renderD128");
            const auto actual = decode_mvc(device, streams, plan);
            std::ofstream out(argv[4], std::ios::binary);
            if (!out.write(reinterpret_cast<const char *>(actual.data()), actual.size()))
                throw std::runtime_error("could not save MVC output");
            for (unsigned view = 0; view < 2; ++view) {
                const auto offset = view * 12 * fixture_layout.size();
                const bool match = std::equal(actual.begin() + offset,
                    actual.begin() + offset + 12 * fixture_layout.size(), expected.begin() + offset);
                std::printf("MVC view %u: 12 pictures, software match=%s\n", view, match ? "yes" : "no");
            }
            return actual == expected ? 0 : 1;
        }
        if (profile == "paff") {
            if (argc < 6 || streams.size() != 24 ||
                expected.size() != paff_layout.width * paff_layout.height * 3 / 2 * 12)
                throw std::invalid_argument("expected the 24-field PAFF fixture and its picture plan");
            std::ifstream plan(argv[5]);
            auto device = std::make_shared<tegra::DrmDevice>(argc == 7 ? argv[6] : "/dev/dri/renderD128");
            const auto actual = decode_paff(device, streams, plan);
            std::ofstream out(argv[4], std::ios::binary);
            if (!out.write(reinterpret_cast<const char *>(actual.data()), actual.size()))
                throw std::runtime_error("could not save PAFF output");
            std::printf("PAFF readback: %zu bytes, software match=%s\n", actual.size(),
                        actual == expected ? "yes" : "no");
            return actual == expected ? 0 : 1;
        }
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
        const char *early_vic = std::getenv("TEGRA_H264_EARLY_VIC");
        const char *retile = std::getenv("TEGRA_H264_CHECK_RETILE");
        const auto actual = decode_fixture(device, streams, parameters,
                                           metadata.is_open() ? &metadata : nullptr,
                                           metadata.is_open() ? (std::string_view(argv[1]) == "baseline" ? 3 : 4) : 0,
                                           early_vic && std::string_view(early_vic) == "1",
                                           retile ? std::string_view(retile) : std::string_view{});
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
