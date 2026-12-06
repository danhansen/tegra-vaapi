#include "nvdec_mpeg2_setup.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace tegra {
namespace {

constexpr std::array<unsigned, 64> zigzag{
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63,
};

// Both EOS records are included in the size passed to Xavier firmware.
constexpr std::array<std::byte, mpeg2_eos_bytes> eos{
    std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0xb7},
    std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
    std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0xb7},
    std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
};

void write(Mpeg2FirmwareSetup &setup, unsigned offset, unsigned bytes, std::uint32_t value)
{
    for (unsigned i = 0; i < bytes; ++i)
        setup[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

bool has_start_code(const std::byte *bytes)
{
    return bytes[0] == std::byte{0} && bytes[1] == std::byte{0} && bytes[2] == std::byte{1};
}

bool valid_slice(Mpeg2SliceView slice, unsigned max_row)
{
    if (!slice.data || slice.size < 5 || !has_start_code(slice.data) ||
        slice.data[3] < std::byte{1} || std::to_integer<unsigned>(slice.data[3]) > max_row)
        return false;
    for (size_t i = 4; i + 2 < slice.size; ++i)
        if (has_start_code(slice.data + i))
            return false;
    return true;
}

bool valid_motion(const Mpeg2Picture &picture)
{
    const auto &codes = picture.f_code;
    if (picture.version == MpegVersion::mpeg2)
        return !picture.full_pel[0] && !picture.full_pel[1] &&
            std::all_of(codes.begin(), codes.end(), [](unsigned code) { return code >= 1 && code <= 15; });

    return picture.version == MpegVersion::mpeg1 &&
        picture.frame_pred_frame_dct &&
        !picture.intra_dc_precision && !picture.concealment_motion_vectors &&
        !picture.intra_vlc_format && !picture.alternate_scan && !picture.q_scale_type &&
        !picture.top_field_first &&
        std::all_of(codes.begin(), codes.end(), [](unsigned code) { return code <= 7; }) &&
        codes[0] == codes[1] && codes[2] == codes[3] &&
        (picture.type == 1 || codes[0]) && (picture.type != 3 || codes[2]);
}

bool has_zero_weight(const Mpeg2Matrix &matrix)
{
    return std::find(matrix.begin(), matrix.end(), 0) != matrix.end();
}

} // namespace

Mpeg2Matrix mpeg2_matrix_to_raster(const Mpeg2Matrix &scan_order)
{
    Mpeg2Matrix raster{};
    for (size_t i = 0; i < zigzag.size(); ++i)
        raster[zigzag[i]] = scan_order[i];
    return raster;
}

Mpeg2SliceStream mpeg2_slice_stream(const std::vector<Mpeg2SliceView> &slices)
{
    if (slices.empty() || slices.size() > std::numeric_limits<std::uint32_t>::max() / sizeof(std::uint32_t))
        throw std::invalid_argument("invalid MPEG-2 slice table length");

    std::size_t extent = eos.size();
    for (const auto &slice : slices) {
        if (slice.size > std::numeric_limits<std::uint32_t>::max() - extent || !valid_slice(slice, 0xaf))
            throw std::invalid_argument("invalid complete MPEG-2 slice");
        extent += slice.size;
    }

    Mpeg2SliceStream stream;
    stream.bytes.reserve(extent);
    stream.offsets.reserve(slices.size());
    for (const auto &slice : slices) {
        stream.offsets.push_back(static_cast<std::uint32_t>(stream.bytes.size()));
        stream.bytes.insert(stream.bytes.end(), slice.data, slice.data + slice.size);
    }
    stream.bytes.insert(stream.bytes.end(), eos.begin(), eos.end());
    return stream;
}

Mpeg2FirmwareSetup mpeg2_picture_setup(const Mpeg2Picture &picture,
                                      const Mpeg2SliceStream &stream, unsigned pitch, bool second_field)
{
    const bool field = picture.structure != Mpeg2Structure::frame;
    if (!picture.width || !picture.height || picture.width > 4095 || picture.height > 4095 ||
        (field && (picture.version != MpegVersion::mpeg2 || picture.frame_pred_frame_dct ||
                   (picture.structure != Mpeg2Structure::top && picture.structure != Mpeg2Structure::bottom))) ||
        (!field && second_field) ||
        picture.type < 1 || picture.type > 3 || picture.intra_dc_precision > 3 ||
        pitch < picture.width || pitch % 64 ||
        stream.bytes.size() <= eos.size() || stream.bytes.size() > std::numeric_limits<std::uint32_t>::max() ||
        stream.offsets.empty() || stream.offsets.size() > std::numeric_limits<std::uint32_t>::max() ||
        has_zero_weight(picture.intra) || has_zero_weight(picture.non_intra) ||
        !valid_motion(picture))
        throw std::invalid_argument("invalid MPEG-2 firmware picture arguments");

    const auto payload_size = stream.bytes.size() - eos.size();
    if (stream.offsets.front() != 0 || !std::equal(eos.begin(), eos.end(), stream.bytes.begin() + payload_size))
        throw std::invalid_argument("invalid MPEG-2 stream framing");
    const auto slice_rows = picture.version == MpegVersion::mpeg1
        ? (picture.height + 15) / 16 : mpeg2_frame_slice_rows(picture.height);
    const auto max_row = std::min(0xafU, field ? slice_rows / 2 : slice_rows);
    for (size_t i = 0; i < stream.offsets.size(); ++i) {
        const auto start = stream.offsets[i];
        const size_t end = i + 1 < stream.offsets.size() ? stream.offsets[i + 1] : payload_size;
        if (end > payload_size || end < start ||
            !valid_slice({stream.bytes.data() + start, end - start}, max_row))
            throw std::invalid_argument("invalid MPEG-2 slice offset");
    }

    Mpeg2FirmwareSetup setup{};
    write(setup, 0x48, 4, static_cast<std::uint32_t>(stream.bytes.size()));
    write(setup, 0x4c, 4, static_cast<std::uint32_t>(stream.offsets.size()));
    // The firmware receives the macroblock-rounded dimensions. The
    // decoded surface retains the visible rectangle for VIC readback.
    write(setup, 0x54, 2, (picture.width + 15) & ~15U);
    write(setup, 0x56, 2, (picture.height + 15) & ~15U);
    write(setup, 0x58, 1, static_cast<unsigned>(picture.structure));
    write(setup, 0x59, 1, picture.type);
    write(setup, 0x5a, 1, picture.intra_dc_precision);
    write(setup, 0x5b, 1, picture.frame_pred_frame_dct);
    write(setup, 0x5c, 1, picture.concealment_motion_vectors);
    write(setup, 0x5d, 1, picture.intra_vlc_format);
    write(setup, 0x5e, 1, 0x0c); // TBL GOB_16, with both fields woven into the frame.
    for (unsigned i = 0; i < picture.f_code.size(); ++i)
        write(setup, 0x60 + i, 1, picture.f_code[i]);
    write(setup, 0x64, 2, (picture.width + 15) / 16);
    write(setup, 0x66, 2, (picture.height + 15) / 16);
    write(setup, 0x68, 4, pitch);
    write(setup, 0x6c, 4, pitch);
    write(setup, 0x8e, 2, picture.alternate_scan);
    write(setup, 0x90, 2, second_field);
    write(setup, 0x98, 4, picture.q_scale_type);
    write(setup, 0x9c, 4, picture.top_field_first);
    write(setup, 0xa0, 4, picture.full_pel[0]);
    write(setup, 0xa4, 4, picture.full_pel[1]);
    for (unsigned i = 0; i < picture.intra.size(); ++i) {
        write(setup, 0xa8 + i, 1, picture.intra[i]);
        write(setup, 0xe8 + i, 1, picture.non_intra[i]);
    }
    return setup;
}

} // namespace tegra
