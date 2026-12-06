#include "nvdec_vc1_setup.hpp"

#include <stdexcept>

namespace tegra {
namespace {

constexpr std::array<std::byte, 16> eos{
    std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x0a},
    std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
    std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x0a},
};

void put(Mpeg2FirmwareSetup &setup, unsigned offset, unsigned count, unsigned value)
{
    for (unsigned i = 0; i < count; ++i)
        setup[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

} // namespace

Mpeg2SliceStream vc1_frame_stream(const std::vector<std::byte> &annex_b)
{
    if (annex_b.size() < 5 || annex_b[0] != std::byte{0} || annex_b[1] != std::byte{0} ||
        annex_b[2] != std::byte{1} || annex_b[3] != std::byte{0x0d})
        throw std::invalid_argument("expected a VC-1 Advanced frame start code");
    Mpeg2SliceStream stream;
    stream.offsets.push_back(0);
    for (std::size_t i = 4; i + 3 < annex_b.size(); ++i) {
        if (annex_b[i] != std::byte{0} || annex_b[i + 1] != std::byte{0} || annex_b[i + 2] != std::byte{1})
            continue;
        if (annex_b[i + 3] != std::byte{0x0b} || i + 4 == annex_b.size())
            throw std::invalid_argument("unexpected start code within a VC-1 frame");
        stream.offsets.push_back(i);
        i += 3;
    }
    stream.bytes.resize(4); // Firmware bitstream_offset skips this word.
    stream.bytes.insert(stream.bytes.end(), annex_b.begin(), annex_b.end());
    stream.bytes.insert(stream.bytes.end(), eos.begin(), eos.end());
    return stream;
}

Mpeg2FirmwareSetup vc1_picture_setup(const Vc1Picture &p, const Mpeg2SliceStream &stream, unsigned pitch)
{
    constexpr unsigned picture_scratch_bytes = 0x400;
    if (!vc1_extent(p.width, p.height) || p.type < 1 || p.type > 3 || p.dquant > 2 || p.quantizer > 3 ||
        pitch < p.width || pitch % 64 || stream.bytes.size() < 25 || stream.offsets.empty() ||
        stream.offsets.size() > ((p.width + 15) / 16) * ((p.height + 15) / 16))
        throw std::invalid_argument("invalid VC-1 hardware picture");
    Mpeg2FirmwareSetup setup{};
    put(setup, 0x48, 4, 1);
    put(setup, 0x50, 4, stream.bytes.size() - 4);
    put(setup, 0x54, 4, stream.offsets.size());
    put(setup, 0x58, 4, picture_scratch_bytes);
    put(setup, 0x60, 2, p.width);
    put(setup, 0x62, 2, p.height);
    put(setup, 0x64, 1, 2); // Advanced profile.
    put(setup, 0x65, 1, p.postproc);
    put(setup, 0x66, 1, p.pulldown);
    put(setup, 0x68, 1, p.tfcntr);
    put(setup, 0x69, 1, p.finterp);
    put(setup, 0x6a, 1, p.psf);
    put(setup, 0x70, 1, p.dquant);
    put(setup, 0x71, 1, p.panscan);
    put(setup, 0x72, 1, p.refdist);
    put(setup, 0x73, 1, p.quantizer);
    put(setup, 0x74, 1, p.extended_mv);
    put(setup, 0x76, 1, p.overlap);
    put(setup, 0x77, 1, p.vstransform);
    put(setup, 0x13c, 4, vc1_history_bytes(p.width) / 256);
    put(setup, 0x140, 4, pitch);
    put(setup, 0x144, 4, pitch);
    put(setup, 0x160, 2, p.width);
    put(setup, 0x162, 2, p.height);
    put(setup, 0x164, 1, p.loopfilter);
    put(setup, 0x165, 1, p.fastuvmc);
    put(setup, 0x16c, 4, 1); // Advanced-profile transform output.
    return setup;
}

} // namespace tegra
