#include "mpeg-playback.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>

namespace {

constexpr std::array prefix{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x0d}};
constexpr std::array field_prefix{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x0c}};

std::vector<std::byte> frame(const char *path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto length = input.tellg();
    if (length <= 0 || length > 1024 * 1024)
        throw std::invalid_argument("invalid VC-1 fixture access unit size");
    std::vector<std::byte> data(static_cast<std::size_t>(length));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char *>(data.data()), length))
        throw std::runtime_error("could not read VC-1 fixture access unit");
    const auto first = std::search(data.begin(), data.end(), prefix.begin(), prefix.end());
    if (first == data.end() || data.end() - first < 5)
        throw std::invalid_argument("fixture is missing a VC-1 frame start code");
    return {first, data.end()};
}

tegra::Vc1Picture parameters(const std::vector<std::byte> &data)
{
    tegra::Vc1Picture picture;
    picture.width = 176;
    picture.height = 144;
    picture.pulldown = true;
    picture.refdist = true;
    picture.overlap = true;
    picture.vstransform = true;
    picture.loopfilter = true;
    const auto type = std::to_integer<unsigned>(data[4]) >> 4;
    if (type == 12 || type == 13)
        picture.type = 1;
    else if (type < 8 || type == 15)
        picture.type = 2;
    else if (type < 12)
        picture.type = 3;
    else
        throw std::invalid_argument("unsupported SA00040 fixture picture type");
    return picture;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc < 3) {
        std::cerr << "usage: " << argv[0] << " DRM_NODE ACCESS_UNIT ...\n";
        return 2;
    }
    try {
        std::ifstream soc("/sys/devices/soc0/soc_id");
        unsigned id = 0;
        if (!(soc >> id) || id != 25)
            throw std::runtime_error("this probe requires Tegra194");
        tegra::tools::MpegPlayback playback(argv[1]);
        for (int index = 2; index < argc; ++index) {
            const auto data = frame(argv[index]);
            const auto field = std::search(data.begin() + 4, data.end(), field_prefix.begin(), field_prefix.end());
            if (field != data.end()) {
                tegra::Vc1Picture picture;
                picture.width = 720;
                picture.height = 480;
                picture.interlace = true;
                picture.pulldown = true;
                picture.refdist = true;
                picture.overlap = true;
                picture.vstransform = true;
                picture.loopfilter = true;
                const auto pair_type = (std::to_integer<unsigned>(data[4]) >> 3) & 7;
                picture.type = pair_type >= 4 ? 3 : pair_type >= 2 ? 2 : 1;
                playback.picture(picture.width, picture.height, picture.type,
                    [&](auto &decoder, auto forward, auto backward) {
                        return decoder.decode_fields(picture, {data.begin(), field}, {field, data.end()},
                                                     forward, backward);
                    });
                continue;
            }
            const auto picture = parameters(data);
            playback.picture(picture.width, picture.height, picture.type,
                [&](auto &decoder, auto forward, auto backward) {
                    return decoder.decode(picture, data, forward, backward);
                });
        }
        playback.drain("VC-1 Advanced");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
