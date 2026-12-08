#pragma once

#include "nvdec_hevc.hpp"

#include <charconv>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <sstream>
#include <string_view>

namespace tegra::diagnostic {

inline std::vector<std::byte> read_binary(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto bytes = input.tellg();
    if (bytes <= 0 || bytes > static_cast<std::streamoff>(hevc_max_access_unit_bytes))
        throw std::invalid_argument("invalid fixture size: " + path.string());
    std::vector<std::byte> data(static_cast<std::size_t>(bytes));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char *>(data.data()), bytes))
        throw std::runtime_error("could not read fixture: " + path.string());
    return data;
}

struct AppleMultiviewFixture {
    std::array<HevcSequence, 2> sequences;
    std::array<std::vector<std::byte>, 2> packets;
    HevcLayerSyntax layer{1, 1, true, false, false};
};

inline AppleMultiviewFixture read_apple_pair(const std::filesystem::path &path)
{
    AppleMultiviewFixture fixture;
    fixture.packets = {read_binary(path / "base.hevc"), read_binary(path / "dependent.hevc")};
    if (fixture.packets[0].size() != 48790 || fixture.packets[1].size() != 22826)
        throw std::invalid_argument("expected the validated first Apple multiview access unit");

    const auto scaling = read_binary(path / "scaling.bin");
    // The fixture extractor validates these values against both VA records.
    auto &base = fixture.sequences[0];
    base.width = base.height = 1280;
    base.depth = 10;
    base.max_cb = 5;
    base.transform_depth_inter = 1;
    base.default_l0 = 2;
    base.qp_delta_depth = 2;
    base.poc_bits = 11;
    base.smooth_intra = base.sign_data_hiding = base.weighted_pred = base.loop_filter_across_slices = false;
    auto &matrices = base.scaling_lists.emplace();
    if (scaling.size() != sizeof(matrices))
        throw std::invalid_argument("unexpected Apple scaling payload size");
    std::memcpy(&matrices, scaling.data(), scaling.size());
    fixture.sequences[1] = base;
    fixture.sequences[1].list_modification = true;
    return fixture;
}

inline HevcPicture read_picture(std::istream &plan, unsigned expected_id)
{
    std::string line;
    if (!std::getline(plan, line))
        throw std::runtime_error("truncated HEVC picture plan");
    std::istringstream row(line);
    tegra::HevcPicture picture;
    unsigned nal, count;
    if (!(row >> picture.id >> picture.poc >> nal >> count) ||
        picture.id != expected_id || count > 16 || nal > 31)
        throw std::runtime_error("invalid HEVC picture record");
    picture.idr = nal == 19 || nal == 20;
    picture.cra = nal == 21;
    picture.reference = picture.idr || picture.cra || (nal & 1);
    for (unsigned index = 0; index < count; ++index) {
        tegra::H264Slots::PictureId id;
        if (!(row >> id) || !id || id >= picture.id)
            throw std::runtime_error("invalid HEVC temporal reference identity");
        picture.references.push_back(id);
    }
    if (row >> std::ws && !row.eof())
        throw std::runtime_error("unexpected HEVC picture metadata");
    return picture;
}

inline std::vector<std::array<HevcPicture, 2>> read_picture_pairs(const std::filesystem::path &directory,
                                                                  unsigned pairs)
{
    std::ifstream plan(directory / "pictures.tsv");
    std::vector<std::array<HevcPicture, 2>> pictures;
    for (unsigned index = 0; index < pairs; ++index)
        pictures.push_back({read_picture(plan, 2 * index + 1), read_picture(plan, 2 * index + 2)});
    return pictures;
}

inline unsigned parse_pair_count(std::string_view argument)
{
    unsigned pairs = 0;
    const auto [end, error] = std::from_chars(argument.data(), argument.data() + argument.size(), pairs);
    if (error != std::errc{} || end != argument.data() + argument.size() || !pairs || pairs > 124)
        throw std::invalid_argument("expected between 1 and 124 pairs");
    return pairs;
}

} // namespace tegra::diagnostic
