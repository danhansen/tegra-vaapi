#include "nvdec_mpeg4_setup.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace tegra {
namespace {

constexpr std::array<std::byte, 16> eos{
    std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0xb1},
    std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
    std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0xb1},
    std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
};

void write(Mpeg4FirmwareSetup &setup, unsigned offset, unsigned bytes, std::uint32_t value)
{
    for (unsigned i = 0; i < bytes; ++i)
        setup[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

bool has_zero_weight(const std::array<std::uint8_t, 64> &matrix)
{
    return std::find(matrix.begin(), matrix.end(), 0) != matrix.end();
}

} // namespace

unsigned mpeg4_time_bits(unsigned resolution)
{
    if (!resolution || resolution > 65535)
        throw std::invalid_argument("invalid MPEG-4 time increment resolution");
    unsigned bits = 1;
    for (unsigned value = (resolution - 1) >> 1; value; value >>= 1)
        ++bits;
    return bits;
}

Mpeg4Picture Mpeg4FieldTiming::normalize(Mpeg4Picture picture)
{
    if (width_ != picture.width || height_ != picture.height || resolution_ != picture.time_resolution) {
        width_ = picture.width;
        height_ = picture.height;
        resolution_ = picture.time_resolution;
        frame_ticks_ = 0;
    }
    if (!picture.interlaced || picture.type != 2)
        return picture;

    // The first intervening B picture establishes the frame interval.
    // Normalize both firmware distances before it applies field parity.
    if (!frame_ticks_)
        frame_ticks_ = picture.past_distance;
    if (!frame_ticks_ || picture.reference_distance % frame_ticks_ || picture.past_distance % frame_ticks_)
        throw std::invalid_argument("interlaced MPEG-4 B-VOP is off the established frame cadence");
    picture.reference_distance /= frame_ticks_;
    picture.past_distance /= frame_ticks_;
    return picture;
}

std::vector<std::byte> mpeg4_vop_stream(const std::byte *data, std::size_t size)
{
    if (!data || size < 5 || size > std::numeric_limits<std::uint32_t>::max() - eos.size() ||
        data[0] != std::byte{0} || data[1] != std::byte{0} ||
        data[2] != std::byte{1} || data[3] != std::byte{0xb6})
        throw std::invalid_argument("expected a bounded MPEG-4 VOP");
    std::vector<std::byte> stream;
    stream.reserve(size + eos.size());
    stream.insert(stream.end(), data, data + size);
    stream.insert(stream.end(), eos.begin(), eos.end());
    return stream;
}

Mpeg4FirmwareSetup mpeg4_picture_setup(const Mpeg4Picture &picture, std::size_t stream_size, unsigned pitch)
{
    if (!picture.width || !picture.height || picture.width > 4095 || picture.height > 4095 ||
        pitch < picture.width || pitch % 64 || !picture.time_bits || picture.time_bits > 16 ||
        picture.type > 2 || !picture.forward_code || picture.forward_code > 7 ||
        !picture.backward_code || picture.backward_code > 7 || !picture.reference_distance ||
        !picture.past_distance || picture.reference_distance > 65535 ||
        (picture.type == 2 && picture.past_distance >= picture.reference_distance) ||
        (!picture.interlaced && (picture.top_field_first || picture.alternate_scan)) ||
        stream_size <= eos.size() + 4 || stream_size > std::numeric_limits<std::uint32_t>::max() ||
        has_zero_weight(picture.intra) || has_zero_weight(picture.non_intra))
        throw std::invalid_argument("invalid MPEG-4 firmware picture");

    Mpeg4FirmwareSetup setup{};
    const unsigned width = (picture.width + 15) & ~15U;
    const unsigned height = (picture.height + 15) & ~15U;
    write(setup, 0x48, 4, static_cast<std::uint32_t>(stream_size));
    write(setup, 0x4c, 4, 1); // One complete VOP.
    write(setup, 0x50, 4, 1024); // Bytes of picture scratch.
    write(setup, 0x58, 2, width);
    write(setup, 0x5a, 2, height);
    write(setup, 0x5c, 1, picture.time_bits);
    write(setup, 0x5d, 1, picture.resync_disabled);
    write(setup, 0x5e, 1, 0x0c); // TBL GOB_16 on the observed Xavier path.
    write(setup, 0x60, 4, width);
    write(setup, 0x64, 4, height);
    write(setup, 0x68, 4, pitch);
    write(setup, 0x6c, 4, pitch);
    write(setup, 0x88, 4, width / 16 + 17); // History units of 256 bytes.
    write(setup, 0x8c, 4, picture.reference_distance);
    write(setup, 0x90, 4, picture.reference_distance);
    write(setup, 0x94, 4, picture.past_distance);
    write(setup, 0x98, 4, picture.past_distance);
    write(setup, 0xa0, 2, picture.forward_code);
    write(setup, 0xa2, 2, picture.backward_code);
    write(setup, 0xa4, 1, picture.interlaced);
    write(setup, 0xa5, 1, picture.matrix_quantization);
    write(setup, 0xa6, 1, picture.quarter_sample);
    write(setup, 0xa9, 1, picture.type);
    write(setup, 0xaa, 1, picture.rounding);
    write(setup, 0xab, 1, picture.alternate_scan);
    write(setup, 0xac, 1, picture.top_field_first);
    for (unsigned i = 0; i < picture.intra.size(); ++i) {
        write(setup, 0xb0 + i, 1, picture.intra[i]);
        write(setup, 0xf0 + i, 1, picture.non_intra[i]);
    }
    return setup;
}

} // namespace tegra
