#include "nvdec_vp8_setup.hpp"

#include <limits>
#include <stdexcept>

namespace tegra {
namespace {
namespace defaults {
#include "vp8_default_probabilities.inc"
}

void write(Vp8FirmwareSetup &setup, unsigned offset, unsigned bytes, unsigned value)
{
    for (unsigned i = 0; i < bytes; ++i)
        setup[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

unsigned align_16(unsigned dimension)
{
    return (dimension + 15U) & ~15U;
}
}

Vp8ProbabilitySeed vp8_xavier_probability_seed()
{
    Vp8ProbabilitySeed seed{};
    for (unsigned i = 0; i < defaults::coefficients.size(); ++i)
        seed[(i / 11) * 12 + i % 11] = static_cast<std::byte>(defaults::coefficients[i]);
    for (unsigned i = 0; i < defaults::luma_mode.size(); ++i)
        seed[0x480 + i] = static_cast<std::byte>(defaults::luma_mode[i]);
    for (unsigned i = 0; i < defaults::chroma_mode.size(); ++i)
        seed[0x484 + i] = static_cast<std::byte>(defaults::chroma_mode[i]);
    for (unsigned i = 0; i < defaults::motion.size(); ++i)
        seed[0x488 + (i / 19) * 20 + i % 19] = static_cast<std::byte>(defaults::motion[i]);
    return seed;
}

unsigned vp8_history_bytes(unsigned coded_width)
{
    if (!coded_width || coded_width > 0x3fff)
        throw std::invalid_argument("invalid VP8 history width");
    return (align_16(coded_width) / 16) * 512;
}

Vp8FirmwareSetup vp8_xavier_picture_setup(const Vp8Frame &frame, std::size_t packet_bytes,
                                         unsigned pitch_bytes)
{
    const auto width = frame.dimensions.width;
    const auto height = frame.dimensions.height;
    if (!width || !height || width > 0x3fff || height > 0x3fff || pitch_bytes < align_16(width) ||
        pitch_bytes % 64 || frame.control.offset > packet_bytes ||
        frame.control.bytes > packet_bytes - frame.control.offset ||
        packet_bytes - frame.control.offset > std::numeric_limits<unsigned>::max())
        throw std::invalid_argument("invalid VP8 setup dimensions or buffer extent");

    Vp8FirmwareSetup setup{};
    write(setup, 0x38, 2, align_16(width));
    write(setup, 0x3a, 2, align_16(height));
    write(setup, 0x3c, 1, frame.key);
    write(setup, 0x3d, 1, frame.version);
    // The public Tegra path uses TBL GOB_2 with firmware concealment.
    write(setup, 0x3f, 1, 1);
    write(setup, 0x40, 4, frame.control.bytes);
    write(setup, 0x44, 4, vp8_history_bytes(width) / 256);
    write(setup, 0x48, 4, packet_bytes - frame.control.offset);
    write(setup, 0x4c, 4, pitch_bytes / 16);
    write(setup, 0x50, 4, pitch_bytes / 16);
    // Both observed ABI locations are used by the public reference.
    const bool feature_update = frame.segmented && frame.update_segment_features;
    write(setup, 0x8c, 1, feature_update);
    write(setup, 0x8d, 1, feature_update);
    return setup;
}

}  // namespace tegra
