#pragma once

#include "nvdec_hevc.hpp"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>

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

} // namespace tegra::diagnostic
