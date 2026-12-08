#include "nvenc_hevc.hpp"
#include "nvenc_hevc_references.hpp"
#include "rbsp.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string>
#include <system_error>

namespace tegra {

namespace {
void copy_hevc_420_rows(const std::byte *input, Nv12Layout visible, std::byte *output,
                        Nv12Layout coded, bool high_depth, bool copy_visible)
{
    const unsigned sample = high_depth ? 2 : 1;
    const unsigned visible_bytes = visible.width * sample;
    const unsigned coded_bytes = coded.width * sample;
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto src_height = visible.height >> plane;
        const auto dst_height = coded.height >> plane;
        const auto unit = sample << plane;
        const auto input_offset = plane ? visible.uv_offset() : visible.luma_offset;
        const auto output_offset = plane ? coded.uv_offset() : coded.luma_offset;
        const unsigned first_row = !copy_visible && visible_bytes == coded_bytes ? src_height : 0;
        for (unsigned y = first_row; y < dst_height; ++y) {
            const auto *from = input + input_offset + std::size_t(std::min(y, src_height - 1)) * visible.stride;
            auto *to = output + output_offset + std::size_t(y) * coded.stride;
            if (copy_visible || y >= src_height)
                std::memcpy(to, from, visible_bytes);
            for (unsigned x = visible_bytes; x < coded_bytes; x += unit)
                std::memcpy(to + x, from + visible_bytes - unit, unit);
        }
    }
}
}  // namespace

void copy_hevc_420_upload(const std::byte *input, unsigned pitch, unsigned width, unsigned height,
                           std::byte *output, Nv12Layout coded, bool high_depth)
{
    copy_hevc_420_rows(input, {width, height, pitch}, output, coded, high_depth, true);
}

void copy_hevc_420_edges(const std::byte *input, std::size_t input_length, Nv12Layout visible,
                         std::byte *output, std::size_t output_length, Nv12Layout coded,
                         bool high_depth, bool copy_visible)
{
    const auto plane_size = [high_depth](Nv12Layout layout) {
        return high_depth ? P010Layout{layout.width, layout.height, layout.stride,
                                       layout.luma_offset, layout.chroma_offset, layout.storage_rows}.size()
                          : layout.size();
    };
    if (visible.width > coded.width || visible.height > coded.height ||
        input_length < plane_size(visible) || output_length < plane_size(coded))
        throw std::invalid_argument("invalid linear HEVC padding surfaces");

    copy_hevc_420_rows(input, visible, output, coded, high_depth, copy_visible);
}

namespace {
constexpr unsigned page = 4096;
constexpr unsigned plane_alignment = 128 * 1024;
constexpr unsigned read = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr unsigned rw = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr unsigned sector = DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT;

unsigned align(unsigned value, unsigned multiple)
{
    return (value + multiple - 1) & ~(multiple - 1);
}

unsigned ceil_log2(unsigned value)
{
    unsigned bits = 0;
    for (unsigned n = value - 1; n; n >>= 1)
        ++bits;
    return bits;
}

struct Layout {
    NvencHevcFormat format;
    unsigned width, height, sample_bytes, luma_pitch, source_uv_pitch, recon_uv_pitch;
    unsigned y_bytes, input_uv_bytes, recon_uv_bytes, history, capacity, ctbs, me;

    bool full_chroma() const { return std::holds_alternative<Pixel444>(format); }
    unsigned depth_offset() const { return sample_bytes == 2 ? 2U : 0U; }
    unsigned y_stride() const { return sample_bytes * luma_pitch; }

    BlockLinear420 tiled_420(bool reconstruction) const
    {
        const auto stride = (reconstruction ? recon_uv_pitch : source_uv_pitch) * sample_bytes;
        return {width, height, y_stride(), 1, reconstruction ? 0U : y_bytes, false,
                std::get<Pixel420>(format), stride};
    }

    BlockLinear444 tiled_444(bool reconstruction) const
    {
        const auto pitch = reconstruction ? recon_uv_pitch : source_uv_pitch;
        return {width, height, y_stride(), pitch * sample_bytes, 1, reconstruction ? 0U : y_bytes,
                std::get<Pixel444>(format)};
    }

    Linear444 linear_444(unsigned w, unsigned h) const
    {
        return {w, h, align(w * sample_bytes, 256), align(2 * w * sample_bytes, 256),
                std::get<Pixel444>(format)};
    }
};

Layout make_layout(unsigned width, unsigned height, NvencHevcFormat format, NvencHevcCoding coding)
{
    if (!NvencHevc::valid_extent(width, height))
        throw std::invalid_argument("unsupported Xavier HEVC encode dimensions");
    const auto w = align(width, 32), h = align(height, 32), samples = align(w, 64);
    const auto *full = std::get_if<Pixel444>(&format);
    if (!full && format != NvencHevcFormat{Pixel420::nv12} && format != NvencHevcFormat{Pixel420::p010})
        throw std::invalid_argument("unsupported HEVC encode format");
    const auto bytes = full ? sample_bytes(*full) : std::get<Pixel420>(format) == Pixel420::p010 ? 2U : 1U;
    const auto pitch = samples * bytes;
    // The 4:4:4 source uses the coded width, while reference surfaces
    // use the aligned luma pitch. Both firmware fields count samples.
    const auto src_uv = full ? 2 * w : samples;
    const auto recon_uv = full ? 2 * samples : pitch;
    const auto y = align(pitch * align(h, 64), plane_alignment);
    const auto uv = align(src_uv * bytes * align(full ? h : h / 2, 64), plane_alignment);
    const auto recon_uv_bytes = full ? align(recon_uv * bytes * align(h, 64), plane_alignment) :
        bytes == 2 ? align(2 * pitch * align(h, 64), plane_alignment) : uv;
    const unsigned capacity = (coding == NvencHevcCoding::lossless444 ? 6U : 3U) * w * h;
    return {format, w, h, bytes, samples, src_uv, recon_uv, y, uv, recon_uv_bytes,
            align(192 * (w / 16) * (h / 16 + 1), 256), capacity, w * h / 1024,
            align(4 * align(w / 16, 16) * (h / 16), page)};
}

struct Buffer {
    std::shared_ptr<GemBuffer> backing;
    ChannelMapping map;

    Buffer(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel,
           std::size_t size, unsigned flags)
        : backing(std::make_shared<GemBuffer>(device, size)), map(channel, backing, flags) {}

    BufferRange range() const { return map.range(0, backing->size()); }
};

void put(std::byte *target, unsigned offset, unsigned value)
{
    for (unsigned i = 0; i < 4; ++i)
        target[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

unsigned word(const std::byte *source, unsigned offset)
{
    unsigned result = 0;
    for (unsigned i = 0; i < 4; ++i)
        result |= std::to_integer<unsigned>(source[offset + i]) << (8 * i);
    return result;
}

void profile_tier_level(Rbsp &out, unsigned profile, unsigned level, unsigned depth_offset)
{
    out.bits(0, 3); // Profile space and Main tier.
    out.bits(profile, 5);
    out.bits(1U << (31 - profile), 32);
    // HEVC Range Extensions signal the actual Main 4:4:4 depth bound
    // and the lower-bit-rate constraint in the general PTL.
    out.bits(profile == 4 ? (depth_offset ? 0x0c0800 : 0x0e0800) : 0, 24);
    out.bits(0, 24);
    out.bits(level, 8);
}

void ordering(Rbsp &out, unsigned dpb_minus_one, unsigned reorder_frames)
{
    out.bit(true); // Sub-layer ordering information.
    out.ue(dpb_minus_one);
    out.ue(reorder_frames);
    out.ue(0);    // Unspecified maximum latency.
}

std::vector<std::byte> parameter_sets(const Layout &layout, unsigned width, unsigned height, unsigned level,
                                      const std::optional<NvencHevcVui> &vui, unsigned reorder_frames,
                                      NvencHevcCoding coding)
{
    const auto depth_offset = layout.depth_offset();
    const bool fixed_rps = hevc_sps_reference_mode(coding);
    const auto profile = layout.full_chroma() ? 4U : depth_offset ? 2U : 1U;
    std::vector<std::byte> output;
    Rbsp vps;
    vps.bits(0, 4); // VPS ID.
    vps.bits(3, 2); // Base layer internal and available.
    vps.bits(0, 9); // One layer and one sub-layer.
    vps.bit(true);
    vps.bits(0xffff, 16);
    profile_tier_level(vps, profile, level, depth_offset);
    ordering(vps, fixed_rps ? 1 : 4, reorder_frames);
    vps.bits(0, 6); // Maximum layer ID.
    vps.ue(0);     // One layer set.
    vps.bits(0, 2); // Timing and extension absent.
    vps.finish(output, {0x40, 1});

    Rbsp sps;
    sps.bits(1, 8); // VPS ID zero, one sub-layer, temporal nesting.
    profile_tier_level(sps, profile, level, depth_offset);
    sps.ue(0); // SPS ID.
    sps.ue(layout.full_chroma() ? 3 : 1);
    if (layout.full_chroma())
        sps.bit(false); // Code the colour components together.
    sps.ue(layout.width);
    sps.ue(layout.height);
    const unsigned crop_unit = layout.full_chroma() ? 1 : 2;
    const auto right = (layout.width - width) / crop_unit;
    const auto bottom = (layout.height - height) / crop_unit;
    sps.bit(right || bottom);
    if (right || bottom) {
        sps.ue(0);
        sps.ue(right);
        sps.ue(0);
        sps.ue(bottom);
    }
    sps.ue(depth_offset);
    sps.ue(depth_offset);
    sps.ue(4); // Eight POC bits.
    ordering(sps, fixed_rps ? 1 : 4, reorder_frames);
    const unsigned min_cu = coding == NvencHevcCoding::cu8 ? 0 : 1;
    sps.ue(min_cu);
    sps.ue(2 - min_cu); // 32×32 maximum CU.
    sps.ue(0); // 4×4 minimum transform.
    sps.ue(3); // 32×32 maximum transform.
    sps.ue(3);
    sps.ue(3);
    sps.bits(6, 4); // Scaling list off, AMP on, SAO on, PCM off.
    sps.ue(1); // One short-term RPS in the matched firmware policy.
    const unsigned negative = fixed_rps ? 1 : 4;
    sps.ue(negative);
    sps.ue(0);
    for (unsigned i = 0; i < negative; ++i) {
        sps.ue(0);
        sps.bit(i == 0);
    }
    sps.bits(0, 3); // No long-term RPS, temporal MVP or smoothing.
    sps.bit(vui.has_value());
    if (vui) {
        sps.bit(vui->aspect_idc.has_value());
        if (vui->aspect_idc) {
            sps.bits(*vui->aspect_idc, 8);
            if (*vui->aspect_idc == 255) {
                sps.bits(vui->sar_width, 16);
                sps.bits(vui->sar_height, 16);
            }
        }
        sps.bits(0, 3); // No overscan, video signal type or chroma location.
        sps.bit(vui->neutral_chroma);
        sps.bits(0, 3); // Progressive sequence, no field info or default display window.
        sps.bit(vui->time_scale != 0);
        if (vui->time_scale) {
            sps.bits(vui->units_in_tick, 32);
            sps.bits(vui->time_scale, 32);
            sps.bits(0, 2); // No POC timing relation or HRD.
        }
        sps.bit(vui->bitstream_restriction);
        if (vui->bitstream_restriction) {
            sps.bit(false); // No fixed tile structure.
            sps.bit(true);  // Motion vectors may cross picture boundaries.
            sps.bit(true);  // The single slice has consistent reference lists.
            sps.ue(0);      // No minimum spatial segmentation.
            sps.ue(0);      // No extra picture-size limit.
            sps.ue(0);      // No extra coding-unit size limit.
            sps.ue(15);     // Default horizontal and vertical motion vector limits.
            sps.ue(15);
        }
    }
    sps.bit(false); // No SPS extension.
    sps.finish(output, {0x42, 1});

    Rbsp pps;
    pps.ue(0);
    pps.ue(0);
    pps.bits(fixed_rps ? 0 : 1, 7); // CABAC init present only in the explicit-reference modes.
    pps.ue(fixed_rps ? 0 : 3);
    pps.ue(0);
    pps.se(0);     // Default QP 26.
    pps.bits(fixed_rps ? 2 : 3, 3); // Transform skip and optional CU QP deltas.
    if (!fixed_rps)
        pps.ue(0); // CU QP delta depth.
    pps.se(0);
    pps.se(0);
    pps.bits(coding == NvencHevcCoding::lossless444 ? 4 : 0, 6); // Enable bypass only for lossless.
    const bool deblock = coding != NvencHevcCoding::cu8;
    pps.bits(deblock ? 0xc : 0xd, 4); // Slice loop filter, PPS deblocking control and no slice override.
    if (deblock) {
        pps.se(0); // Beta offset.
        pps.se(0); // Tc offset.
    }
    pps.bits(fixed_rps ? 0 : 1, 2); // No scaling list and optional list modification.
    pps.ue(0);      // Parallel merge level minus two.
    pps.bits(0, 2);
    pps.finish(output, {0x44, 1});
    return output;
}

void initialize_rate(Buffer &state, const NvencRateControl &rate, unsigned ip_period)
{
    const auto mapped = state.backing->map_cpu();
    auto *data = mapped.data();
    std::fill_n(data, state.backing->size(), std::byte{0});
    const auto fullness = rate.initial_fullness.value_or(rate.buffer_bits / 10) * 16U;
    put(data, 0, fullness); // NAL CPB fullness in Q4 bits.
    put(data, 4, fullness); // VCL CPB fullness.
    constexpr std::array complexity{24U, 0U, 19U};
    for (unsigned type = 0; type < complexity.size(); ++type) {
        put(data, 0x08 + type * 4, complexity[type]);
        for (unsigned sample = 0; sample < 3; ++sample)
            put(data, 0x14 + (type * 3 + sample) * 4, complexity[type]);
    }
    const auto p_pictures = (rate.intra_period - 1) / ip_period;
    put(data, 0x38, p_pictures * 16);
    put(data, 0x3c, (rate.intra_period - 1 - p_pictures) * 16);
    // Use the published NVENC zero-centered VBR Bavg initialization.
    put(data, 0x50, 256);
    put(data, 0x54, std::clamp(rate.initial_qp ? rate.initial_qp : 26U,
                               rate.min_qp ? rate.min_qp : 1U, rate.max_qp ? rate.max_qp : 51U));
}

void setup_rate(std::byte *data, const Layout &layout, const NvencRateControl &rate, unsigned ip_period)
{
    const bool cbr = rate.mode == NvencRateMode::cbr;
    const auto pixels = layout.ctbs * 1024ULL;
    const auto per_picture = [&](unsigned bitrate) {
        return static_cast<unsigned>(bitrate * 65536ULL / (pixels * rate.fps_256));
    };
    const auto min_qp = rate.min_qp ? rate.min_qp : 1U;
    const auto max_qp = rate.max_qp ? rate.max_qp : 51U;
    const auto seed = [&](unsigned qp) {
        return std::clamp(rate.initial_qp ? rate.initial_qp : qp, min_qp, max_qp);
    };
    const bool reordered = ip_period > 1;
    // The SDK uses different starting quantizers for reordered HEVC GOPs.
    const bool reordered_cbr = cbr && reordered;
    put(data, 0x74, 2 | (seed(reordered_cbr ? 22 : 28) << 8) |
                    (seed(reordered ? 31 : 23) << 16) | (seed(reordered_cbr ? 21 : 25) << 24));
    put(data, 0x78, min_qp * 0x010101 | (max_qp << 24));
    put(data, 0x7c, 0x03060000 | max_qp * 0x0101);
    put(data, 0x80, cbr ? 268 : 286);
    put(data, 0x84, cbr ? 377 : 317);
    put(data, 0x8c, rate.fps_256);
    put(data, 0x90, rate.buffer_bits);
    put(data, 0x94, rate.buffer_bits);
    put(data, 0x98, rate.peak_bps);
    put(data, 0x9c, rate.buffer_bits);
    put(data, 0xa0, rate.peak_bps);
    put(data, 0xa4, rate.intra_period);
    put(data, 0xa8, (rate.intra_period - 1) / ip_period);
    put(data, 0xac, static_cast<unsigned>(rate.buffer_bits * 256ULL / (pixels * 10)));
    put(data, 0xb0, cbr ? 0 : per_picture(rate.target_bps));
    put(data, 0xb4, per_picture(rate.peak_bps));
}

void setup_picture(std::byte *data, std::size_t size, const Layout &layout, int qp, unsigned poc, unsigned type,
                   const std::optional<NvencHevcReference> &past,
                   const std::optional<NvencHevcReference> &future,
                   const std::optional<NvencRateControl> &rate, unsigned ip_period, NvencHevcCoding coding,
                   unsigned intra_period)
{
    const bool predicted = type != 3;
    const bool bidirectional = type == 1;
    std::fill_n(data, size, std::byte{0});
    put(data, 0, 0xc5b70006);
    for (const unsigned offset : {0x04, 0x24, 0x44}) {
        put(data, offset, (layout.width - 1) | ((layout.height - 1) << 16));
        const auto chroma_pitch = offset == 0x24 ? layout.source_uv_pitch : layout.recon_uv_pitch;
        put(data, offset + 4, layout.luma_pitch | (chroma_pitch << 16));
        put(data, offset + 28, layout.full_chroma() ? 0x302 : 2);
    }
    const bool cu16 = coding != NvencHevcCoding::cu8;
    const bool fixed_rps = hevc_sps_reference_mode(coding);
    // Chroma IDC, eight POC bits, CU and TU sizes, AMP, one short-term RPS.
    put(data, 0x64, 0x028f6420 | (cu16 ? 0x80 : 0) | (layout.full_chroma() ? 3 : 1));
    put(data, 0x68, 0x200 | (layout.depth_offset() << 5)); // SAO and bit depth.
    const bool lossless = coding == NvencHevcCoding::lossless444;
    const unsigned qp_byte = static_cast<std::uint8_t>(qp);
    put(data, 0x6c, fixed_rps ? (lossless ? 0x00580000 : 0x00500000) : 0x05d00300);

    // Firmware's CQP comes from the slice table. Retain the measured
    // sequence-level constants for the auxiliary rate-control workspace.
    constexpr std::pair<unsigned, unsigned> rc[] = {
        {0x74, 0x19171c02}, {0x78, 0x33010101}, {0x7c, 0x03063333}, {0x80, 268},
        {0x84, 377}, {0x88, 256}, {0x8c, 24 << 8}, {0x90, 2560000}, {0x94, 2560000},
        {0x98, 1000000}, {0x9c, 2560000}, {0xa0, 1000000}, {0xa4, 8}, {0xa8, 7},
        {0xbc, 0x01000000}, {0xc0, 0x10200},
    };
    if (fixed_rps) {
        put(data, 0x74, 2 | (qp_byte * 0x01010100U));
        put(data, 0x78, lossless ? qp_byte * 0x010101U : 0x33000000);
        put(data, 0x7c, lossless ? 0 : 0x03063333);
        put(data, 0xa4, intra_period);
        put(data, 0xbc, 0x01000000);
        put(data, 0xc0, 0x10200);
    } else {
        for (const auto &field : rc)
            put(data, field.first, field.second);
        put(data, 0xac, 64000 / layout.ctbs);
        put(data, 0xb4, 10416 / layout.ctbs);
        if (rate)
            setup_rate(data, layout, *rate, ip_period);
    }
    const auto refs = pack_nvenc_hevc_references(poc, past, future);
    std::copy(refs.temporal.begin(), refs.temporal.end(), data + 0xd4);
    put(data, 0x17c, layout.ctbs);
    put(data, 0x184, 2 | (poc << 16)); // Picture output and POC LSB.
    put(data, 0x18c, 0x400);
    put(data, 0x190, 0xe00);
    put(data, 0x194, 0xc00);
    put(data, 0x198, 0xd00);
    put(data, 0x19c, layout.history);
    put(data, 0x1a0, layout.capacity);
    put(data, 0x1a8, (0x00ffc0a0 | type | (bidirectional ? 0 : 4)) | (ceil_log2(layout.ctbs) << 8));
    put(data, 0x1b0, 128); // Slice status follows HEVC picture status.
    const unsigned nal = bidirectional ? 0x100000 : predicted ? 0x100100 : 0x101301;
    put(data, 0x1bc, nal | (predicted && fixed_rps ? 1U : 0U)); // VCL NAL type and SPS RPS choice.
    put(data, 0x2b0, 0xf00);
    put(data, 0x2c8, 8);
    std::copy(refs.relocation_indices.begin(), refs.relocation_indices.end(), data + 0x2cc);
    put(data, 0x400, layout.ctbs | (qp_byte << 19));
    put(data, 0x404, (cu16 ? 0x18cc0200 : 0x18cc0300) | (bidirectional ? 2U : predicted ? 0U : 4U));
    if (predicted) {
        if (!fixed_rps) {
            put(data, 0x1c8, bidirectional ? 0x00010001 : 1);
            put(data, 0x1cc, refs.negative_delta_minus1);
            put(data, 0x1ec, 1 | (refs.positive_delta_minus1 << 16));
            if (bidirectional)
                put(data, 0x20c, 1U << 16); // The positive anchor is used by this picture.
            put(data, 0x40c, 1); // Override the PPS default to one active reference.
        }
        put(data, 0x288, bidirectional ? 2 : 1); // NumPocTotalCurr.
        put(data, 0x2dc, bidirectional ? 0x201 : 1);
    }

    // One set of mode decision, quant and ME controls, measured for the
    // Xavier encoder's progressive I picture mode.
    constexpr std::pair<unsigned, unsigned> tables[] = {
        {0xc04, 0xffffffff}, {0xc08, 0xffffffff}, {0xc0c, 0xffffffff}, {0xc10, 0xffffffff},
        {0xc18, 0x3fffffff}, {0xc1c, 0x0f00f70f}, {0xc20, 0x0001781f},
        {0xc4c, 0x283a0000}, {0xc5c, 0x12222780}, {0xd00, 0xaaff056b},
        {0xd04, 0x000fffaa}, {0xd08, 0x000f0f0f}, {0xe00, 0x00074002}, {0xe0c, 0x28000280},
        {0xe14, 0xa0c00000}, {0xe90, 0x0ffe0400}, {0xe94, 0x06003694}, {0xe98, 0x46880000},
    };
    for (const auto &field : tables)
        put(data, field.first, field.second);
    if (fixed_rps) {
        // These coding and filter tables accompany the vendor no-delta CQP mode.
        constexpr std::pair<unsigned, unsigned> constant_qp[] = {
            {0xc1c, 0x0e00070f}, {0xc20, 0x0001701f}, {0xc5c, 0x01111000},
            {0xe0c, 0x00000280}, {0xe14, 0xa9000000}, {0xe2c, 0x3c3c0089},
            {0xe30, 0x89003c3c}, {0xe34, 3}, {0xe5c, 0x1c080800},
            {0xe60, 0x00000808}, {0xe90, 0x07fe0000}, {0xe94, 0x06005649},
        };
        for (const auto &field : constant_qp)
            put(data, field.first, field.second);
        return;
    }
    if (cu16) {
        // Use the vendor fast preset's paired mode-decision and filter settings.
        constexpr std::pair<unsigned, unsigned> fast[] = {
            {0xc1c, 0x0e00f70f}, {0xc5c, 0x12222200}, {0xe18, 0x00000124},
            {0xe5c, 0x3c180000}, {0xe60, 0x00000018}, {0xe64, 0x00000003},
            {0xe90, 0x088c0400}, {0xe94, 0x0632364a},
        };
        for (const auto &field : fast)
            put(data, field.first, field.second);
    }
    for (unsigned i = 0; i < 4; ++i) {
        const auto offset = 0xe2c + 12 * i;
        put(data, offset, i == 3 ? 0xff1e0c0c : 0xff0c0c00);
        put(data, offset + 4, i == 3 ? 0x000c0c1e : 0x00000c0c);
        put(data, offset + 8, 3);
    }
}

void method(Gather &gather, unsigned address, unsigned value)
{
    gather.append(0x10100002);
    gather.append(address / 4);
    gather.append(value);
}

void bind(Gather &gather, unsigned address, BufferRange range, unsigned flags = 0)
{
    gather.append(0x10100002);
    gather.append(address / 4);
    gather.address(0, range, 8, flags);
}
}  // namespace

bool NvencHevcSurface::poisoned() const
{
    return luma_->poisoned() || chroma_->poisoned();
}

void NvencHevcSurface::blit(Vic42 &vic, Linear420View destination, Pixel420 format,
                      std::optional<VicRect> region, VicTransform transform) const
{
    vic.blit_tiled_420(luma_, chroma_, layout(), std::move(destination), format, region, transform);
}

void NvencHevcSurface::detile(Vic42 &vic, std::shared_ptr<GemBuffer> destination,
                              Nv12Layout destination_layout, std::optional<VicRect> source_region) const
{
    blit(vic, {destination_layout, std::move(destination)}, layout().format, source_region, {});
}

void NvencHevcSurface::detile(Vic42 &vic, std::shared_ptr<GemBuffer> destination,
                              Linear444 destination_layout, std::optional<VicRect> source_region) const
{
    vic.detile_444(luma_, chroma_, layout_444(), std::move(destination), destination_layout, source_region);
}

NvencHevcReferenceControls pack_nvenc_hevc_references(unsigned poc,
    std::optional<NvencHevcReference> past, std::optional<NvencHevcReference> future)
{
    if (poc > 255 || (past && (past->picture_slot >= 16 || past->poc >= poc || poc - past->poc > 127)) ||
        (future && (!past || future->picture_slot >= 16 || future->picture_slot == past->picture_slot ||
                    future->poc > 255 || future->poc <= poc || future->poc - poc > 127)))
        throw std::invalid_argument("invalid HEVC short-term references");

    NvencHevcReferenceControls controls{};
    auto &block = controls.temporal;
    std::fill_n(block.begin(), 16, std::byte{0xfe});
    std::fill_n(block.begin() + 16, 144, std::byte{0xff});
    controls.relocation_indices.fill(std::byte{0xff});
    if (!past)
        return controls;

    const int before = poc - past->poc;
    const int after = future ? future->poc - poc : 0;
    // Reference identifiers survive across jobs. The gather binds their
    // planes in ascending slot order, compacted to this job's references.
    const unsigned past_relocation = future && past->picture_slot > future->picture_slot ? 1 : 0;
    block[0] = static_cast<std::byte>(past->picture_slot << 1);
    block[0x10] = static_cast<std::byte>(before);
    controls.relocation_indices[0] = static_cast<std::byte>(past_relocation);
    controls.negative_delta_minus1 = before - 1;
    std::array<int, 2> distance{};
    distance[past_relocation] = before;
    if (future) {
        block[8] = static_cast<std::byte>(future->picture_slot << 1);
        block[0x18] = static_cast<std::byte>(256 - after);
        controls.relocation_indices[8] = static_cast<std::byte>(1 - past_relocation);
        controls.positive_delta_minus1 = after - 1;
        distance[1 - past_relocation] = -after;
    }

    const unsigned count = future ? 2 : 1;
    std::fill_n(block.begin() + 0x20, 16 * count, std::byte{0});
    // Firmware indexes both matrix axes by compact relocation, after list lookup.
    for (unsigned from = 0; from < count; ++from) {
        for (unsigned to = 0; to < count; ++to) {
            const unsigned offset = 0x20 + 16 * from + 2 * to;
            const auto scale = static_cast<std::uint16_t>(256 * distance[to] / distance[from]);
            block[offset] = static_cast<std::byte>(scale & 0xff);
            block[offset + 1] = static_cast<std::byte>(scale >> 8);
        }
    }
    std::fill_n(block.begin() + 0xa0, 8, std::byte{0xfe});
    if (future)
        block[0xa0] = std::byte{0};
    return controls;
}

struct NvencHevc::Workspace {
    struct Reconstruction {
        Buffer y, uv;
        std::weak_ptr<const NvencHevcSurface> published;

        Reconstruction(const std::shared_ptr<const DrmDevice> &device,
                       const std::shared_ptr<EngineChannel> &channel, const Layout &layout)
            : y(device, channel, layout.y_bytes, rw), uv(device, channel, layout.recon_uv_bytes, rw) {}

        bool poisoned() const { return y.backing->poisoned() || uv.backing->poisoned(); }
        bool available() const { return published.expired() && !poisoned(); }
    };

    const Layout layout;
    Buffer setup, status, packet, history, rate, input;
    std::unique_ptr<Buffer> alternate_input;
    Buffer *prepared_slot = nullptr;
    std::shared_ptr<GemBuffer> prepared_source;
    std::array<std::unique_ptr<Reconstruction>, 3> recon;
    // A client can retain a reconstruction after it leaves the prediction chain.
    // Keep a few mapped pairs so subsequent pictures can reuse them after release.
    std::array<std::unique_ptr<Reconstruction>, 3> retired;
    unsigned next_retired = 0;
    std::unique_ptr<Reconstruction> pending;
    std::array<std::unique_ptr<Buffer>, 2> me;
    unsigned anchor_poc = 0, anchor_slot = 0, output_slot = 0, next_me_slot = 1, last_b_poc = 0;
    std::optional<unsigned> previous_anchor_poc;
    unsigned ip_period = 1;

    Workspace(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel,
              Layout selected)
        : layout(selected), setup(device, channel, 2 * page, read),
          status(device, channel, 1052672, rw), packet(device, channel, align(layout.capacity, page), rw),
          history(device, channel, align(layout.history, page), rw), rate(device, channel, page, rw),
          input(device, channel, std::max<std::size_t>(layout.y_bytes + layout.input_uv_bytes,
                layout.full_chroma() ? layout.linear_444(layout.width, layout.height).size() :
                    Nv12Layout{layout.width, layout.height, align(layout.y_stride(), 256)}.size()), read)
    {}

    const Reconstruction &latest() const { return *recon[output_slot]; }
};

bool NvencHevc::valid_extent(unsigned width, unsigned height)
{
    return width >= min_width && width <= max_width &&
           height >= min_height && height <= max_height && (width | height) % 2 == 0;
}

void NvencHevcVui::validate() const
{
    if (aspect_idc && *aspect_idc > 16 && *aspect_idc != 255)
        throw std::invalid_argument("reserved HEVC aspect ratio");
    if (aspect_idc == 255 && (sar_width > 0xffff || sar_height > 0xffff))
        throw std::invalid_argument("invalid extended HEVC sample aspect ratio");
    if (bool(units_in_tick) != bool(time_scale))
        throw std::invalid_argument("invalid HEVC VUI timing");
}

bool NvencHevc::valid_level(unsigned level, unsigned width, unsigned height, unsigned frame_rate)
{
    // HEVC Annex A dimensions and luma rate. The Main and Main10 DPB
    // limit is at least six pictures at these bounds; the SPS signals five.
    struct Limit { unsigned level, picture, rate; };
    constexpr Limit limits[] = {
        {30, 36864, 552960}, {60, 122880, 3686400}, {63, 245760, 7372800},
        {90, 552960, 16588800}, {93, 983040, 33177600},
        {120, 2228224, 66846720}, {123, 2228224, 133693440},
        {150, 8912896, 267386880}, {153, 8912896, 534773760},
    };
    const auto match = std::find_if(std::begin(limits), std::end(limits),
                                    [&](const Limit &limit) { return limit.level == level; });
    if (match == std::end(limits) || !valid_extent(width, height))
        return false;
    const auto w = align(width, 32);
    const auto h = align(height, 32);
    const auto area = std::uint64_t(w) * h;
    const auto rate_num = frame_rate & 0xffff;
    const auto rate_den = std::max(1U, frame_rate >> 16);
    return area <= match->picture && std::uint64_t(w) * w <= 8ULL * match->picture &&
           std::uint64_t(h) * h <= 8ULL * match->picture &&
           (!frame_rate || (rate_num && area * rate_num <= std::uint64_t(match->rate) * rate_den));
}

NvencHevc::NvencHevc(std::shared_ptr<const DrmDevice> device, unsigned width, unsigned height, NvencHevcFormat format,
                     unsigned level, std::optional<NvencRateControl> rate, NvencHevcCoding coding, unsigned intra_period,
                     std::shared_ptr<CodecPlacement> placement)
    : device_(std::move(device)), channel_(EngineChannel::open_nvenc(device_, std::move(placement))),
      sync_(device_->ioctl()), width_(width), height_(height), level_(level), intra_period_(intra_period),
      coding_(coding), rate_(std::move(rate))
{
    if (sync_.id() >= (1U << 10))
        throw std::invalid_argument("NVENC syncpoint is outside the supported gather range");
    if (!valid_level(level, width, height))
        throw std::invalid_argument("unsupported HEVC Main tier level");
    if (coding_ == NvencHevcCoding::cu16_vbr &&
        (!std::holds_alternative<Pixel420>(format) || (rate_ && rate_->mode != NvencRateMode::vbr)))
        throw std::invalid_argument("16x16 minimum HEVC CU mode requires 4:2:0 VBR");
    if (hevc_sps_reference_mode(coding_) && (rate_ || !intra_period_ || intra_period_ > 256))
        throw std::invalid_argument("no-delta HEVC CQP requires a valid intra period");
    if (coding_ == NvencHevcCoding::lossless444 &&
        !(format == NvencHevcFormat{Pixel444::nv24} || format == NvencHevcFormat{Pixel444::p410}))
        throw std::invalid_argument("HEVC lossless requires 8-bit or 10-bit 4:4:4");
    if (rate_)
        rate_->validate(256);
    work_ = std::make_unique<Workspace>(device_, channel_, make_layout(width, height, format, coding_));
    if (rate_)
        initialize_rate(work_->rate, *rate_, 1);
}

NvencHevc::~NvencHevc() = default;

Nv12Layout NvencHevc::source_layout() const
{
    const auto &layout = work_->layout;
    if (layout.full_chroma())
        throw std::logic_error("HEVC encoder requires a 4:4:4 source layout");
    return source_layout_420(width_, height_, std::get<Pixel420>(layout.format));
}

Nv12Layout NvencHevc::source_layout_420(unsigned width, unsigned height, Pixel420 format)
{
    const auto coded_width = align(width, 32);
    return {coded_width, align(height, 32), align(coded_width * (format == Pixel420::nv12 ? 1U : 2U), 256)};
}

Linear444 NvencHevc::source_layout_444() const
{
    const auto &layout = work_->layout;
    return layout.linear_444(layout.width, layout.height);
}

NvencHevcReconstruction NvencHevc::snapshot_reconstruction()
{
    std::lock_guard lock(mutex_);
    if (failed_ || !index_)
        throw std::logic_error("HEVC encoder has no validated reconstruction");
    const auto &recon = work_->latest();
    const auto y = recon.y.backing->map_cpu();
    const auto uv = recon.uv.backing->map_cpu();
    return {{y.data(), y.data() + recon.y.backing->size()},
            {uv.data(), uv.data() + recon.uv.backing->size()}};
}

std::vector<std::byte> NvencHevc::download_reconstruction(Vic42 &vic,
                                                           std::shared_ptr<const NvencHevcSurface> retained)
{
    std::lock_guard lock(mutex_);
    if (failed_ || !index_)
        throw std::logic_error("HEVC encoder has no validated reconstruction");
    auto &work = *work_;
    // CPU reconstruction readback uses the primary input as staging.
    if (work.prepared_slot == &work.input) {
        work.prepared_slot = nullptr;
        work.prepared_source.reset();
    }
    const auto &latest = work.latest();
    const auto &configured = work.layout;
    const NvencHevcSurface current(latest.y.backing, latest.uv.backing,
        configured.full_chroma() ? NvencHevcSurface::Layout{configured.tiled_444(true)} :
                                   NvencHevcSurface::Layout{configured.tiled_420(true)}, width_, height_);
    const auto &recon = retained ? *retained : current;
    if (recon.visible_width() != width_ || recon.visible_height() != height_)
        throw std::invalid_argument("HEVC reconstruction does not match this encoder geometry");
    const auto row_bytes = width_ * configured.sample_bytes;
    if (configured.full_chroma()) {
        const auto layout = recon.layout_444();
        if (layout.width != configured.width || layout.height != configured.height ||
            layout.format != std::get<Pixel444>(configured.format))
            throw std::invalid_argument("HEVC 4:4:4 reconstruction does not match this encoder format");
        const auto output = configured.linear_444(width_, height_);
        recon.detile(vic, work.input.backing, output, VicRect{0, 0, width_ - 1, height_ - 1});
        const auto pixels = work.input.backing->map_cpu();
        std::vector<std::byte> visible(3 * row_bytes * height_);
        const auto uv = output.luma_size();
        for (unsigned y = 0; y < height_; ++y) {
            std::copy_n(pixels.data() + y * output.stride, row_bytes, visible.data() + y * row_bytes);
            std::copy_n(pixels.data() + uv + y * output.chroma_stride, 2 * row_bytes,
                        visible.data() + (height_ + 2 * y) * row_bytes);
        }
        return visible;
    }
    const auto layout = recon.layout();
    if (layout.width != configured.width || layout.height != configured.height ||
        layout.format != std::get<Pixel420>(configured.format))
        throw std::invalid_argument("HEVC 4:2:0 reconstruction does not match this encoder format");
    const Nv12Layout output{width_, height_, align(row_bytes, 256)};
    // The source tile is private and idle after NVENC completion. VIC
    // overwrites it again on the next encode.
    recon.detile(vic, work.input.backing, output, VicRect{0, 0, width_ - 1, height_ - 1});
    const auto pixels = work.input.backing->map_cpu();
    std::vector<std::byte> visible(row_bytes * height_ * 3 / 2);
    for (unsigned y = 0; y < height_ * 3 / 2; ++y)
        std::copy_n(pixels.data() + y * output.stride, row_bytes, visible.data() + y * row_bytes);
    return visible;
}

NvencHevcResult NvencHevc::encode_idr(Vic42 &vic, std::shared_ptr<GemBuffer> source, int qp,
                                     const std::optional<NvencRateControl> &rate, bool reset_rate, unsigned frame_rate,
                                     std::optional<NvencHevcOrder> order, std::optional<NvencHevcVui> vui,
                                     const HevcPackedPrefix &prefix, const HevcCqpClientHeaders *client)
{
    if (vui)
        vui->validate();
    return encode(vic, std::move(source), qp, PictureType::idr, rate, reset_rate, frame_rate, order, vui, prefix, client);
}

NvencHevcResult NvencHevc::encode_p(Vic42 &vic, std::shared_ptr<GemBuffer> source, int qp,
                                     const std::optional<NvencRateControl> &rate, bool reset_rate,
                                     std::optional<NvencHevcOrder> order, const HevcPackedPrefix &prefix,
                                     const HevcCqpClientHeaders *client, const HevcInputPipeline *pipeline)
{
    return encode(vic, std::move(source), qp, PictureType::p, rate, reset_rate, 0, order, std::nullopt, prefix, client, pipeline);
}

NvencHevcResult NvencHevc::encode_b(Vic42 &vic, std::shared_ptr<GemBuffer> source, int qp, NvencHevcOrder order,
                                   const std::optional<NvencRateControl> &rate, bool reset_rate,
                                   const HevcPackedPrefix &prefix)
{
    return encode(vic, std::move(source), qp, PictureType::b, rate, reset_rate, 0, order, std::nullopt, prefix, nullptr);
}

NvencHevcResult NvencHevc::encode(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                        int qp, PictureType type,
                               const std::optional<NvencRateControl> &update, bool reset_rate, unsigned frame_rate,
                               std::optional<NvencHevcOrder> order, std::optional<NvencHevcVui> vui,
                               const HevcPackedPrefix &prefix_headers, const HevcCqpClientHeaders *client, const HevcInputPipeline *pipeline)
{
    const bool predicted = type != PictureType::idr;
    const bool bidirectional = type == PictureType::b;
    if (client && coding_ != NvencHevcCoding::cu16_cqp)
        throw std::invalid_argument("packed HEVC sequence requires native no-delta CQP");
    if (!prefix_headers.permits_picture_type(bidirectional ? 2U : predicted ? 1U : 0U))
        throw std::invalid_argument("packed HEVC AUD disagrees with the picture type");
    const bool reordered = order.has_value();
    const unsigned ip_period = order ? order->ip_period : 1;
    std::lock_guard lock(mutex_);
    auto &work = *work_;
    const bool lossless = coding_ == NvencHevcCoding::lossless444;
    const int minimum_qp = -6 * static_cast<int>(work.layout.depth_offset());
    if (lossless ? qp != minimum_qp : qp < 0 || qp > 51)
        throw std::invalid_argument("invalid HEVC constant QP");
    if (failed_ || work.input.backing->poisoned())
        throw std::logic_error("HEVC encoder requires a new session after a failed submission");
    if (index_ == std::numeric_limits<unsigned>::max())
        throw std::overflow_error("HEVC encoder picture index exhausted");
    if (reordered && (ip_period < 2 || ip_period > 3 || order->poc > 255 || (!predicted && order->poc)))
        throw std::invalid_argument("unsupported reordered HEVC picture configuration");
    if (predicted && (!index_ || work.anchor_poc == 255 || work.ip_period != ip_period ||
                      work.recon[work.anchor_slot]->poisoned()))
        throw std::invalid_argument("HEVC inter picture needs an active IDR prediction chain");

    const unsigned poc = order ? order->poc : predicted ? work.anchor_poc + 1 : 0;
    const unsigned previous_slot = (work.anchor_slot + 2) % 3;
    const unsigned target = !predicted ? 0 : reordered ? (work.anchor_slot + 1) % 3 : work.anchor_slot ^ 1U;
    if (bidirectional && (!work.previous_anchor_poc || poc <= *work.previous_anchor_poc ||
                          poc >= work.anchor_poc || poc <= work.last_b_poc ||
                          work.recon[previous_slot]->poisoned()))
        throw std::invalid_argument("HEVC B picture requires past and future anchors");
    if (predicted && !bidirectional && (poc <= work.anchor_poc || poc - work.anchor_poc > ip_period))
        throw std::invalid_argument("HEVC P picture must advance display order");
    const auto &layout = work.layout;
    if (update)
        update->validate(256);
    const auto &rate = update ? update : rate_;
    if (coding_ == NvencHevcCoding::cu16_vbr && (reordered || !rate || rate->mode != NvencRateMode::vbr))
        throw std::invalid_argument("16x16 minimum HEVC CU mode requires I/P VBR");
    if (hevc_sps_reference_mode(coding_) && (reordered || rate || poc >= intra_period_))
        throw std::invalid_argument("no-delta HEVC CQP requires an I/P GOP with an SPS reference");
    auto &slot = work.recon[target];
    std::unique_ptr<Workspace::Reconstruction> replacement;
    // Weak expiry prevents an old picture from being locked after we decide
    // to reuse its allocation. No caller can acquire the planes separately.
    if (!slot || !slot->available()) {
        const auto candidate = std::find_if(work.retired.begin(), work.retired.end(),
                                            [](const auto &entry) { return entry && entry->available(); });
        if (candidate != work.retired.end())
            replacement = std::move(*candidate);
        else
            replacement = std::make_unique<Workspace::Reconstruction>(device_, channel_, layout);
    }
    auto &recon = replacement ? *replacement : *slot;
    std::optional<NvencHevcReference> past, future;
    if (bidirectional) {
        past = NvencHevcReference{previous_slot, *work.previous_anchor_poc};
        future = NvencHevcReference{work.anchor_slot, work.anchor_poc};
    } else if (predicted) {
        past = NvencHevcReference{reordered ? work.anchor_slot : 0, work.anchor_poc};
    }
    if (predicted) {
        for (auto &me : work.me)
            if (!me)
                me = std::make_unique<Buffer>(device_, channel_, layout.me, rw);
        if (work.anchor_poc == 0) {
            const auto initial = work.me[0]->backing->map_cpu();
            std::fill_n(initial.data(), layout.me, std::byte{0});
        }
    }
    auto result = prefix_headers.aud();
    if (!predicted && client) {
        result.insert(result.end(), client->annex_b.begin(), client->annex_b.end());
    } else if (!predicted) {
        const unsigned scale = frame_rate ? frame_rate & 0xffffU : rate ? rate->fps_256 : 0;
        if (!vui && scale) {
            const unsigned tick = frame_rate ? std::max(1U, frame_rate >> 16) : 256U;
            const unsigned divisor = std::gcd(scale, tick);
            vui = NvencHevcVui{std::nullopt, 0, 0, tick / divisor, scale / divisor};
        }
        const auto headers = parameter_sets(layout, width_, height_, level_, vui, ip_period - 1, coding_);
        result.insert(result.end(), headers.begin(), headers.end());
    }
    result.insert(result.end(), prefix_headers.sei().begin(), prefix_headers.sei().end());
    Buffer *input_slot = &work.input;
    const bool prepared = pipeline && pipeline->prepared && work.prepared_slot &&
                          work.prepared_source == source;
    if (prepared)
        input_slot = work.prepared_slot;
    work.prepared_slot = nullptr;
    work.prepared_source.reset();
    if (layout.full_chroma()) {
        vic.tile_444(std::move(source), source_layout_444(), work.input.backing, layout.tiled_444(false));
    } else if (!prepared) {
        const auto geometry = source_layout();
        const auto input = layout.tiled_420(false);
        if (input.format == Pixel420::p010)
            vic.tile_p010(std::move(source), {geometry.width, geometry.height, geometry.stride},
                          work.input.backing, input);
        else
            vic.tile_420(std::move(source), geometry, work.input.backing, input);
    }
    {
        const auto mapped = work.setup.backing->map_cpu();
        setup_picture(mapped.data(), work.setup.backing->size(), layout, qp, poc,
                      static_cast<unsigned>(type), past, future, rate, ip_period, coding_, intra_period_);
        const auto status = work.status.backing->map_cpu();
        std::fill_n(status.data(), 144, std::byte{0});
    }
    auto input_use = input_slot->backing->access_.reserve();
    auto y_use = recon.y.backing->access_.reserve();
    auto uv_use = recon.uv.backing->access_.reserve();
    std::array<const Workspace::Reconstruction *, 2> references{};
    if (bidirectional) {
        references = {work.recon[previous_slot].get(), work.recon[work.anchor_slot].get()};
        if (previous_slot > work.anchor_slot)
            std::swap(references[0], references[1]);
    } else if (predicted) {
        references[0] = work.recon[work.anchor_slot].get();
    }
    std::array<std::optional<BackingAccess::Reservation>, 2> reference_y, reference_uv;
    for (unsigned i = 0; i < references.size() && references[i]; ++i) {
        reference_y[i].emplace(references[i]->y.backing->access_.reserve());
        reference_uv[i].emplace(references[i]->uv.backing->access_.reserve());
    }
    Gather gather(bidirectional ? 64 : predicted ? 56 : 44);
    // RC mode, output reconstruction, slice status and timer.
    method(gather, 0x700, 0x1903 | (rate ? static_cast<unsigned>(rate->mode) << 24 : 0U));
    method(gather, 0x704, index_);
    method(gather, 0x200, 3); // HEVC application.
    bind(gather, 0x710, work.setup.range());
    bind(gather, 0x718, work.status.range());
    bind(gather, 0x71c, work.packet.range());
    bind(gather, 0x720, work.history.range());
    bind(gather, 0x724, work.rate.range());
    bind(gather, 0x734, input_slot->map.range(0, layout.y_bytes), sector);
    const auto uv = input_slot->map.range(layout.y_bytes, layout.input_uv_bytes);
    bind(gather, 0x740, uv, sector);
    bind(gather, 0x744, uv, sector);
    if (predicted) {
        bind(gather, 0x738, work.me[work.next_me_slot ^ 1U]->range());
        bind(gather, 0x73c, work.me[work.next_me_slot]->range());
        for (unsigned i = 0; i < references.size() && references[i]; ++i) {
            bind(gather, 0x400 + i * 4, references[i]->y.range(), sector);
            bind(gather, 0x440 + i * 4, references[i]->uv.range(), sector);
        }
    }
    bind(gather, 0x730, recon.y.range(), sector);
    bind(gather, 0x74c, recon.uv.range(), sector);
    method(gather, 0x300, 0x100);
    gather.append(0x20000001);
    gather.append((1U << 10) | sync_.id());

    drm_tegra_submit_cmd command{};
    command.type = DRM_TEGRA_SUBMIT_CMD_GATHER_UPTR;
    command.gather_uptr.words = gather.words().size();
    drm_tegra_channel_submit submit{};
    submit.context = channel_->channel().id();
    submit.num_bufs = gather.relocations().size();
    submit.num_cmds = 1;
    submit.gather_data_words = command.gather_uptr.words;
    submit.bufs_ptr = reinterpret_cast<std::uintptr_t>(gather.relocations().data());
    submit.cmds_ptr = reinterpret_cast<std::uintptr_t>(&command);
    submit.gather_data_ptr = reinterpret_cast<std::uintptr_t>(gather.words().data());
    submit.syncpt.id = sync_.id();
    submit.syncpt.increments = 1;
    if (rate && (rate != rate_ || work.ip_period != ip_period || reset_rate))
        initialize_rate(work.rate, *rate, ip_period);
    if (pipeline && layout.format != NvencHevcFormat{Pixel420::nv12})
        throw std::invalid_argument("HEVC lookahead requires NV12 input");
    // Select before handing the job to NVENC so a selection failure
    // cannot interrupt the producer's wait after a successful submit.
    const auto next = pipeline ? pipeline->next() : HevcNextInput{};
    if (next.linear && !next.result)
        throw std::invalid_argument("missing HEVC input preparation state");
    failed_ = true;
    work.pending = std::move(replacement);
    try {
        if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit HEVC NVENC picture");
        if (next.linear) {
            if (!work.alternate_input) {
                // Memory pressure can disable lookahead before any VIC work
                // is submitted. The next job can still use its normal slot.
                try {
                    work.alternate_input = std::make_unique<Buffer>(device_, channel_, work.input.backing->size(), read);
                } catch (const std::bad_alloc &) {
                } catch (const std::system_error &error) {
                    if (error.code() != std::errc::not_enough_memory)
                        next.result->failure = std::current_exception();
                }
            }
            if (work.alternate_input) {
                try {
                    auto *dest = input_slot == &work.input ? work.alternate_input.get() : &work.input;
                    vic.tile_420(next.linear, source_layout(), dest->backing, layout.tiled_420(false));
                    work.prepared_slot = dest;
                    work.prepared_source = next.linear;
                    next.result->ready = true;
                } catch (...) {
                    // Retire and validate the current encode independently.
                    next.result->failure = std::current_exception();
                }
            }
        }
        if (!sync_.wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("HEVC NVENC picture timed out");
    } catch (...) {
        input_use.poison();
        y_use.poison();
        uv_use.poison();
        for (unsigned i = 0; i < references.size() && references[i]; ++i) {
            reference_y[i]->poison();
            reference_uv[i]->poison();
        }
        throw;
    }

    auto report = work.status.backing->map_cpu(GemBuffer::CpuAccess::read);
    const auto bits = word(report.data(), 8);
    const auto status_word = word(report.data(), 4);
    const auto average_qp = word(report.data(), 20) >> 16;
    // The firmware reports the signed lossless quantizer in this 16-bit field.
    const bool valid_qp = lossless ? average_qp == static_cast<std::uint16_t>(qp) : average_qp <= 51;
    const auto bytes = bits / 8;
    const std::uint64_t coded_cells = 16ULL * word(report.data(), 40) + 4ULL * word(report.data(), 48) +
                                     word(report.data(), 56);
    const std::uint64_t inter_cells = 16ULL * word(report.data(), 44) + 4ULL * word(report.data(), 52) +
                                     word(report.data(), 60);
    if (word(report.data(), 0) != index_ || (status_word != 0 && status_word != 2) ||
        word(report.data(), 16) != (0x10000U | static_cast<unsigned>(type)) || word(report.data(), 32) ||
        bits % 8 || bytes < 6 || bytes > layout.capacity || !valid_qp ||
        coded_cells + inter_cells != 16ULL * layout.ctbs || (!predicted && inter_cells))
        throw std::runtime_error("invalid HEVC picture status " + std::to_string(status_word) +
                                 ", bits " + std::to_string(bits) + ", intra cells " + std::to_string(coded_cells) +
                                 ", inter cells " + std::to_string(inter_cells));
    report.finish();
    auto payload = work.packet.backing->map_cpu(GemBuffer::CpuAccess::read);
    const auto *data = reinterpret_cast<const unsigned char *>(payload.data());
    const auto prefix = data[2] == 1 ? 3U : 4U;
    if (data[0] || data[1] || (prefix == 4 && (data[2] || data[3] != 1)) ||
        bytes <= prefix + 2 || data[prefix] != ((bidirectional ? 0U : predicted ? 1U : 19U) << 1) || data[prefix + 1] != 1)
        throw std::runtime_error("HEVC NVENC output is missing the requested picture NAL unit");

    // Commit prediction state only after the caller's access unit is ready.
    if (client)
        append_translated_hevc_cqp_slice(result, payload.data(), bytes, client->poc_bits, client->initial_qp);
    else
        result.insert(result.end(), payload.data(), payload.data() + bytes);
    payload.finish();
    auto published = std::shared_ptr<const NvencHevcSurface>(new NvencHevcSurface(
        recon.y.backing, recon.uv.backing, layout.full_chroma() ?
        NvencHevcSurface::Layout{layout.tiled_444(true)} : NvencHevcSurface::Layout{layout.tiled_420(true)},
        width_, height_));
    recon.published = published;
    if (work.pending) {
        if (slot && !slot->poisoned()) {
            const auto empty = std::find(work.retired.begin(), work.retired.end(), nullptr);
            if (empty != work.retired.end())
                *empty = std::move(slot);
            else
                work.retired[work.next_retired++ % work.retired.size()] = std::move(slot);
        }
        slot = std::move(work.pending);
    }
    ++index_;
    work.output_slot = target;
    work.next_me_slot = predicted ? work.next_me_slot ^ 1U : 1U;
    if (bidirectional) {
        work.last_b_poc = poc;
    } else {
        work.previous_anchor_poc = reordered && predicted ? std::optional{work.anchor_poc} : std::nullopt;
        work.anchor_slot = target;
        work.anchor_poc = poc;
        work.ip_period = ip_period;
        work.last_b_poc = 0;
    }
    rate_ = rate;
    failed_ = false;
    return {std::move(result), coded_cells, inter_cells, lossless ? 0U : average_qp, std::move(published)};
}
}  // namespace tegra
