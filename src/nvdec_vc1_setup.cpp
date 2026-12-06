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

Mpeg2SliceStream vc1_frame_stream(const std::vector<std::byte> &annex_b, Vc1Profile profile, bool second_field)
{
    const auto start = second_field ? std::byte{0x0c} : std::byte{0x0d};
    if (annex_b.size() < 5 || annex_b[0] != std::byte{0} || annex_b[1] != std::byte{0} ||
        annex_b[2] != std::byte{1} || annex_b[3] != start || (second_field && profile != Vc1Profile::advanced))
        throw std::invalid_argument("unexpected VC-1 picture start code");
    Mpeg2SliceStream stream;
    stream.offsets.push_back(0);
    // WMV3 payloads are not start-code escaped. Their framing is
    // supplied by the container, with one compressed slice per picture.
    if (profile == Vc1Profile::advanced) {
        for (std::size_t i = 4; i + 3 < annex_b.size(); ++i) {
            if (annex_b[i] != std::byte{0} || annex_b[i + 1] != std::byte{0} || annex_b[i + 2] != std::byte{1})
                continue;
            if (annex_b[i + 3] != std::byte{0x0b} || i + 4 == annex_b.size())
                throw std::invalid_argument("unexpected start code within a VC-1 frame");
            stream.offsets.push_back(i);
            i += 3;
        }
    }
    stream.bytes.resize(4); // Firmware bitstream_offset skips this word.
    stream.bytes.insert(stream.bytes.end(), annex_b.begin(), annex_b.end());
    stream.bytes.insert(stream.bytes.end(), eos.begin(), eos.end());
    return stream;
}

Mpeg2FirmwareSetup vc1_picture_setup(const Vc1Picture &p, const Mpeg2SliceStream &stream, unsigned pitch)
{
    constexpr unsigned picture_scratch_bytes = 0x400;
    const bool advanced = p.profile == Vc1Profile::advanced;
    if (!vc1_extent(p.width, p.height) || p.type < 1 || p.type > 4 || p.dquant > 2 || p.quantizer > 3 || p.max_b_frames > 7 ||
        ((p.luma_range || p.chroma_range) && !advanced) ||
        (p.range_reduction && p.profile != Vc1Profile::main) || (p.reduced_range && !p.range_reduction) ||
        p.luma_range.value_or(0) > 7 || p.chroma_range.value_or(0) > 7 ||
        pitch < p.width || pitch % 64 || stream.bytes.size() < 25 || stream.offsets.empty() ||
        stream.offsets.size() > ((p.width + 15) / 16) * ((p.height + 15) / 16))
        throw std::invalid_argument("invalid VC-1 hardware picture");
    Mpeg2FirmwareSetup setup{};
    put(setup, 0x48, 4, 1);
    put(setup, 0x50, 4, stream.bytes.size() - 4);
    put(setup, 0x54, 4, stream.offsets.size());
    put(setup, 0x58, 4, picture_scratch_bytes);
    const auto width = advanced ? p.width : (p.width + 15) & ~15U;
    const auto height = advanced ? p.height : (p.height + 15) & ~15U;
    put(setup, 0x60, 2, width);
    put(setup, 0x62, 2, height);
    put(setup, 0x64, 1, advanced ? 2 : 1); // Firmware combines Simple and Main.
    put(setup, 0x65, 1, p.postproc);
    put(setup, 0x66, 1, p.pulldown);
    put(setup, 0x67, 1, p.interlace);
    put(setup, 0x68, 1, p.tfcntr);
    put(setup, 0x69, 1, p.finterp);
    put(setup, 0x6a, 1, p.psf);
    put(setup, 0x6c, 1, p.multires);
    put(setup, 0x6d, 1, p.syncmarker);
    put(setup, 0x6e, 1, p.range_reduction);
    put(setup, 0x6f, 1, p.max_b_frames);
    put(setup, 0x70, 1, p.dquant);
    put(setup, 0x71, 1, p.panscan);
    put(setup, 0x72, 1, p.refdist);
    put(setup, 0x73, 1, p.quantizer);
    put(setup, 0x74, 1, p.extended_mv);
    put(setup, 0x75, 1, p.extended_dmv);
    put(setup, 0x76, 1, p.overlap);
    put(setup, 0x77, 1, p.vstransform);
    put(setup, 0x13c, 4, vc1_history_bytes(p.width) / 256);
    put(setup, 0x140, 4, pitch);
    put(setup, 0x144, 4, pitch);
    put(setup, 0x160, 2, width);
    put(setup, 0x162, 2, height);
    put(setup, 0x164, 1, p.loopfilter);
    put(setup, 0x165, 1, p.fastuvmc);
    auto display_flags = unsigned(advanced); // Advanced-profile transform output.
    if (p.transforms_display()) {
        // Xavier cannot transform chroma alone. Enable luma processing
        // too and use the untouched reconstruction for display luma.
        const auto luma = p.reduced_range ? 7 : p.luma_range.value_or(0);
        const auto chroma = p.reduced_range ? std::optional<unsigned>{7} : p.chroma_range;
        display_flags |= 1U | (1U << 1) | (luma << 2);
        if (chroma)
            display_flags |= (1U << 5) | (*chroma << 6);
        // The firmware gets the full pitch from FrameStride and its
        // low byte from the transform-output field.
        display_flags |= (pitch & 0xffU) << 9;
    }
    put(setup, 0x16c, 4, display_flags);
    return setup;
}

} // namespace tegra
