#include "apple-mvhevc-fixture.hpp"

#include <iostream>

namespace {

void run(const char *node, const std::filesystem::path &directory, unsigned pairs)
{
    using tegra::diagnostic::read_binary;
    const auto fixture = tegra::diagnostic::read_apple_pair(directory);
    const auto pictures = tegra::diagnostic::read_picture_pairs(directory, pairs);

    const auto &sequence = fixture.sequences[0];
    const tegra::P010Layout linear{sequence.width, sequence.height, 2 * sequence.width};
    const auto device = std::make_shared<tegra::DrmDevice>(node);
    tegra::NvdecHevc decoder(device, sequence.depth, sequence.width, sequence.height);
    tegra::Vic42 vic(device);
    const auto readback = std::make_shared<tegra::GemBuffer>(device, linear.size(), tegra::GemBuffer::Usage::cpu_read);
    const auto emit = [&](const tegra::HevcPicture &picture, const tegra::HevcDecoded &frame) {
        vic.detile_p010(frame.pixels, frame.layout, readback, linear);
        {
            const auto pixels = readback->map_cpu(tegra::GemBuffer::CpuAccess::read);
            std::cout << "FRAME " << picture.id << ' ' << picture.poc << ' ' << linear.size() << '\n';
            std::cout.write(reinterpret_cast<const char *>(pixels.data()), linear.size());
            std::cout.flush();
            if (!std::cout)
                throw std::runtime_error("could not send HEVC pixels to the verifier");
        }
        std::string result;
        if (!std::getline(std::cin, result) || result != "OK")
            throw std::runtime_error("HEVC picture was rejected by the verifier");
    };

    for (const auto &pair : pictures) {
        const auto packet = [&](const auto &picture) {
            return read_binary(directory / (std::to_string(picture.id) + ".hevc"));
        };
        const std::array packets{packet(pair[0]), packet(pair[1])};
        emit(pair[0], decoder.decode_multiview_base(fixture.sequences, packets, fixture.layer, true, pair));
        emit(pair[1], decoder.decode_multiview_dependent());
    }
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 4) {
        std::cerr << "usage: " << argv[0] << " DRM_NODE PREPARED_DIRECTORY PAIRS\n";
        return 2;
    }
    try {
        run(argv[1], argv[2], tegra::diagnostic::parse_pair_count(argv[3]));
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
