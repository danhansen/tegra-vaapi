#include "nvenc_h264.hpp"
#include "nvenc_h264_references.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>

namespace tegra {
namespace {

constexpr unsigned page = 4096;
constexpr unsigned plane_alignment = 128 * 1024;

unsigned align(unsigned value, unsigned alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

unsigned plane_bytes(unsigned pitch, unsigned rows)
{
    return align(pitch * align(rows, 64), plane_alignment);
}

unsigned width_mb(const BlockLinear420 &layout) { return align(layout.width, 16) / 16; }
unsigned height_mb(const BlockLinear420 &layout) { return align(layout.height, 16) / 16; }

struct Sizes {
    explicit Sizes(const BlockLinear420 &layout)
        : macroblocks(width_mb(layout) * height_mb(layout)), packet_capacity(768 * macroblocks),
          history(384 * width_mb(layout)),
          colocated(align(64 * width_mb(layout) * align(height_mb(layout), 2), page)),
          me(align(4 * align(width_mb(layout), 16) * align(height_mb(layout), 2), page)) {}

    unsigned macroblocks, packet_capacity, history, colocated, me;
};
constexpr auto read = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr auto write = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr auto sector = DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT;

struct Buffer {
    std::shared_ptr<tegra::GemBuffer> backing;
    tegra::ChannelMapping mapping;

    Buffer(const std::shared_ptr<const tegra::DrmDevice> &device,
           const std::shared_ptr<const tegra::EngineChannel> &channel,
           std::size_t bytes, unsigned access)
        : backing(std::make_shared<tegra::GemBuffer>(device, bytes)),
          mapping(channel, backing, access) {}

    void fill(std::byte value)
    {
        const auto cpu = backing->map_cpu();
        std::fill_n(cpu.data(), backing->size(), value);
    }
};

void set_le(std::byte *bytes, unsigned offset, unsigned value)
{
    for (unsigned i = 0; i < 4; ++i)
        bytes[offset + i] = static_cast<std::byte>(value >> (i * 8));
}

unsigned get_le(const std::byte *bytes, unsigned offset)
{
    unsigned value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= std::to_integer<unsigned>(bytes[offset + i]) << (i * 8);
    return value;
}

void set_u16(std::byte *bytes, unsigned offset, unsigned value)
{
    bytes[offset] = static_cast<std::byte>(value);
    bytes[offset + 1] = static_cast<std::byte>(value >> 8);
}

void make_intra_tables(std::byte *data, unsigned me, unsigned md, unsigned quant, bool transform8x8, bool cabac)
{
    // Documented C5B7 ME controls with the measured Xavier one-picture policy.
    // These enable the default refinement and integer search hints.
    set_le(data, me, 0x00074002);
    set_le(data, me + 4, 0x0c004001);
    for (unsigned i = 0; i < 4; ++i)
        set_le(data, me + 8 + i * 4, std::array{0x03fc1ffcU, 0x281a0280U, 1U, 0xa0c00000U}[i]);
    for (unsigned i = 0; i < 4; ++i) {
        const auto stamp = me + 44 + i * 12;
        set_le(data, stamp, i == 3 ? 0xff1e0c0c : 0xff0c0c00);
        set_le(data, stamp + 4, i == 3 ? 0x0c0c1e : 0x0c0c);
        set_le(data, stamp + 8, 3);
    }
    set_le(data, me + 144, 0x07fe0000);
    set_le(data, me + 148, 0x06005694);
    set_le(data, me + 152, 0x46880000);

    const unsigned intra8x8_modes = transform8x8 ? 0x1ffU << 9 : 0;
    set_le(data, md + 4, 0x1ff | intra8x8_modes | (0xfU << 18) | (0xfU << 22));
    set_le(data, md + 8, 0x7f | (0xfU << 8) | (0xfU << 16) | (0xeU << 24));
    set_le(data, md + 36, 0x00040018);
    set_le(data, md + 48, 0xffff0000);
    set_le(data, md + 52, 0x1ce2ffff);
    set_le(data, md + 56, 0xa4c80000);
    set_le(data, md + 60, 0x21);

    // Quantization run vectors, plane thresholds and transform dead zones.
    set_le(data, quant, 0xaaff056b);
    set_le(data, quant + 4, 0x000fffaa);
    set_le(data, quant + 8, cabac ? 0x000f0f0f : 0xc00f0f0f);
    if (!cabac)
        set_le(data, quant + 12, 0x080f080f);
    constexpr std::array luma4x4_intra{
        0x3ffU, 0x36eU, 0x334U, 0x2aaU, 0x36eU, 0x334U, 0x2aaU, 0x200U,
        0x334U, 0x2aaU, 0x200U, 0x19aU, 0x2aaU, 0x200U, 0x19aU, 0x19aU,
    };
    constexpr std::array luma4x4_inter{
        0x2aaU, 0x24aU, 0x222U, 0x1c8U, 0x24aU, 0x222U, 0x1c8U, 0x156U,
        0x222U, 0x1c8U, 0x156U, 0x124U, 0x1c8U, 0x156U, 0x124U, 0x112U,
    };
    for (unsigned i = 0; i < 16; ++i) {
        set_u16(data, quant + 16 + i * 2, luma4x4_intra[i]);
        set_u16(data, quant + 48 + i * 2, luma4x4_inter[i]);
        set_u16(data, quant + 84 + i * 2, 0x2aa);
        set_u16(data, quant + 116 + i * 2, 0x156);
    }
    set_u16(data, quant + 80, 0x2aa);
    set_u16(data, quant + 82, 0x156);
}

std::optional<NvencH264RateControl> validate_rate(std::optional<NvencH264RateControl> rate, bool lossless)
{
    if (rate) {
        if (lossless)
            throw std::invalid_argument("rate control is unavailable for lossless H.264");
        rate->validate(NvencH264::max_ip_frames);
    }
    return rate;
}

unsigned fullness_divisor(const NvencH264RateControl &rate)
{
    return rate.mode == NvencH264RateMode::cbr ? 5U : 10U;
}

void initialize_rate(Buffer &state, const NvencH264RateControl &rate, unsigned ip_period)
{
    const auto cpu = state.backing->map_cpu();
    auto *data = cpu.data();
    std::fill_n(data, state.backing->size(), std::byte{0});
    const auto fullness = rate.initial_fullness ? std::uint64_t(*rate.initial_fullness) * 16 :
        std::uint64_t(rate.buffer_bits) * 16 / fullness_divisor(rate);
    set_le(data, 0, static_cast<unsigned>(fullness));
    const std::array complexity{ip_period > 1 ? 28U : 24U, 19U, 48U};
    for (unsigned type = 0; type < complexity.size(); ++type) {
        set_le(data, 0x08 + type * 4, complexity[type]);
        for (unsigned frame = 0; frame < 3; ++frame)
            set_le(data, 0x14 + (type * 3 + frame) * 4, complexity[type]);
    }
    const auto p_pictures = (rate.intra_period - 1) / ip_period;
    set_le(data, 0x38, p_pictures * 16);
    set_le(data, 0x3c, (rate.intra_period - 1 - p_pictures) * 16);
    set_le(data, 0x50, 256); // Initial quantizer scale.
    set_le(data, 0x54, std::clamp(rate.initial_qp ? rate.initial_qp : 26U,
                                 rate.min_qp, rate.max_qp ? rate.max_qp : 51U));
}

void make_rate_setup(std::byte *data, const Sizes &sizes, const NvencH264RateControl &rate, unsigned ip_period)
{
    const bool cbr = rate.mode == NvencH264RateMode::cbr;
    const auto pixels = sizes.macroblocks * 256U;
    const auto fixed_rate = [pixels, &rate](unsigned bitrate) {
        return static_cast<unsigned>(std::uint64_t(bitrate) * 65536 / (std::uint64_t(pixels) * rate.fps_256));
    };
    const unsigned min_qp = rate.min_qp ? rate.min_qp : (cbr ? 0U : 1U);
    const unsigned max_qp = rate.max_qp ? rate.max_qp : 51U;
    const auto seed = [&](unsigned value) {
        return std::clamp(rate.initial_qp ? rate.initial_qp : value, min_qp, max_qp);
    };
    set_le(data, 0x70, 2 | (seed(28) << 8) | (seed(cbr ? 30 : 31) << 16) | (seed(25) << 24));
    set_le(data, 0x74, (min_qp * 0x010101) | (max_qp << 24)); // P/B/I minimums and P maximum.
    set_le(data, 0x78, 0x03060000 | max_qp * 0x0101); // B and I maximum QP.
    set_le(data, 0x80, cbr ? 307 : 317); // B/I quantizer ratio in Q8.
    set_le(data, 0x88, rate.fps_256);
    set_le(data, 0x8c, rate.buffer_bits);
    set_le(data, 0x90, rate.buffer_bits);
    set_le(data, 0x94, rate.peak_bps);
    set_le(data, 0xa0, rate.intra_period);
    set_le(data, 0xa4, (rate.intra_period - 1) / ip_period);
    set_le(data, 0xa8, static_cast<unsigned>(std::uint64_t(rate.buffer_bits) * 256 /
                                            (std::uint64_t(pixels) * fullness_divisor(rate))));
    set_le(data, 0xac, cbr ? 0 : fixed_rate(rate.target_bps));
    set_le(data, 0xb0, fixed_rate(rate.peak_bps));
}

void make_setup(Buffer &config, const BlockLinear420 &layout, const Sizes &sizes, unsigned chroma_pitch,
                const NvencIdrParameters &parameters, unsigned idr_pic_id, unsigned frame, unsigned poc,
                unsigned picture_type, const NvencH264ReferenceList &l0, const NvencH264ReferenceList &l1,
                const std::optional<NvencH264RateControl> &rate)
{
    const bool bidirectional = picture_type == 1;
    const auto &headers = parameters.headers;
    const unsigned qp = parameters.qp;
    const auto cpu = config.backing->map_cpu();
    auto *data = cpu.data();
    std::fill_n(data, config.backing->size(), std::byte{0});
    set_le(data, 0, 0xc5b70006); // NVENC 7.0 picture ABI.
    for (const unsigned surface : {0x04, 0x24, 0x44}) {
        set_le(data, surface, (16 * width_mb(layout) - 1) | ((16 * height_mb(layout) - 1) << 16));
        set_le(data, surface + 4, layout.stride | (chroma_pitch << 16));
        set_le(data, surface + 28, 2); // Xavier GOB layout from the reference trace.
    }
    // This firmware writes slice data. Level signalling lives in the SPS.
    const bool lossless = headers.lossless_444();
    const unsigned chroma = lossless ? (1U << 31) | (3U << 16) : 1U << 16;
    set_le(data, 0x64, headers.profile_idc | chroma | (headers.poc_type << 18) |
                       ((headers.frame_number_bits - 4) << 20) |
                       ((headers.poc_bits - 4) << 24) | (1U << 28));
    set_le(data, 0x68, (unsigned(headers.cabac()) << 8) |
                       ((headers.default_l0_references - 1) << 9) |
                       ((static_cast<unsigned>(static_cast<int>(headers.initial_qp) - 26) & 63) << 21));
    set_le(data, 0x6c, (unsigned(headers.deblocking) << 6) | (unsigned(headers.transform8x8) << 7));
    // Constant QP uses the I entry of the public PPS/RC controls.
    if (lossless) {
        // The traced lossless setup disables rate control and leaves all QPs zero.
        set_le(data, 0x70, 2);
        set_le(data, 0x78, 0x03060000);
    } else {
        set_le(data, 0x70, 2 | ((frame ? qp : 28U) << 8) | ((bidirectional ? qp : 30U) << 16) | (qp << 24));
        set_le(data, 0x74, 51U << 24);
        set_le(data, 0x78, 0x03063333);
        set_le(data, 0x7c, 286);
        set_le(data, 0x80, 307);
        set_le(data, 0x84, 256);
        set_le(data, 0x94, 1'000'000);
        set_le(data, 0xa4, 7);
        set_le(data, 0xa8, 0x6aa);
        set_le(data, 0xb0, 0x8a);
    }
    set_le(data, 0x88, 24U << 8);
    set_le(data, 0x8c, 2'560'000);
    set_le(data, 0x90, 2'560'000);
    set_le(data, 0xa0, 8);
    set_le(data, 0xb8, 0x10000);
    set_le(data, 0xbc, 0x10200);
    if (rate)
        make_rate_setup(data, sizes, *rate, parameters.ip_period);

    constexpr unsigned me_table = 0x200;
    constexpr unsigned md_table = 0x300;
    constexpr unsigned slice_table = 0x400;
    constexpr unsigned quant_table = 0x1400;
    const auto references = pack_nvenc_h264_references(poc, l0, l1);
    std::copy(references.begin(), references.end(), data + 0xc8);
    set_le(data, 0x170, sizes.macroblocks);
    if (frame) {
        set_u16(data, 0x17c, frame);
        set_u16(data, 0x17e, headers.poc_type == 0 ? poc * parameters.poc_step : 0);
    } else {
        set_u16(data, 0x180, idr_pic_id);
    }
    set_le(data, 0x18c, slice_table);
    set_le(data, 0x190, me_table);
    set_le(data, 0x194, md_table);
    set_le(data, 0x198, quant_table);
    set_le(data, 0x19c, sizes.history);
    set_le(data, 0x1a0, sizes.packet_capacity);
    set_le(data, 0x1a8, (picture_type << 2) | (unsigned(!bidirectional) << 4) | (unsigned(headers.cabac()) << 7));
    set_le(data, 0x1b4, 128); // Slice status follows the picture status.

    make_intra_tables(data, me_table, md_table, quant_table, headers.transform8x8, headers.cabac() || lossless);
    set_le(data, slice_table, sizes.macroblocks | (qp << 19));
    const unsigned min_qp = rate && rate->min_qp ? rate->min_qp : 1U;
    const unsigned max_qp = rate && rate->max_qp ? rate->max_qp : 51U;
    set_le(data, slice_table + 8, (min_qp << 8) | (max_qp << 16));
    if (frame)
        // Override the active references. B pictures use one L1 entry.
        set_le(data, slice_table + 12, 1 | (bidirectional ? (parameters.b_l0_references - 1) << 1 : 0));
}

void method(tegra::Gather &gather, unsigned reg, unsigned value)
{
    gather.append(0x10100002);
    gather.append(reg / 4);
    gather.append(value);
}

void address(Gather &gather, unsigned reg, BufferRange range, unsigned flags = 0)
{
    gather.append(0x10100002);
    gather.append(reg / 4);
    gather.address(0, range, 8, flags);
}

void address(Gather &gather, unsigned reg, const Buffer &buffer, unsigned flags = 0)
{
    address(gather, reg, buffer.mapping.range(0, buffer.backing->size()), flags);
}

}  // namespace

std::array<std::byte, 0xa8> pack_nvenc_h264_references(
    std::int16_t poc_in_frames, const NvencH264ReferenceList &l0,
    const NvencH264ReferenceList &l1)
{
    std::array<std::byte, 0xa8> block{};
    std::fill_n(block.begin(), 16, std::byte{0xfe});
    std::fill_n(block.begin() + 16, 144, std::byte{0xff});

    std::array<std::optional<std::int16_t>, 16> slot_poc{};
    bool has_references = false;
    for (unsigned list = 0; list < 2; ++list) {
        const auto &references = list == 0 ? l0 : l1;
        for (unsigned i = 0; i < references.size(); ++i) {
            if (!references[i])
                continue;
            const auto [slot, poc] = *references[i];
            const int distance = poc_in_frames - poc;
            if (slot >= slot_poc.size() || distance < -128 || distance > 127 ||
                (slot_poc[slot] && *slot_poc[slot] != poc))
                throw std::invalid_argument("invalid NVENC H.264 reference slot or picture order");
            slot_poc[slot] = poc;
            block[list * 8 + i] = static_cast<std::byte>(slot << 1);
            block[0x10 + list * 8 + i] = static_cast<std::byte>(distance & 0xff);
            has_references = true;
        }
    }
    if (!has_references)
        return block;

    const bool forward_only = std::none_of(l1.begin(), l1.end(), [](const auto &ref) { return ref.has_value(); });
    for (unsigned row = 0; row < l1.size(); ++row) {
        unsigned equal_poc = 0;
        for (unsigned col = 0; col < l0.size(); ++col) {
            const auto &a = l0[col];
            const auto &b = l1[row];
            if ((!a && !b) || (a && b && a->poc_in_frames == b->poc_in_frames)) {
                equal_poc |= 1U << col;
            } else if (a && forward_only) {
                set_u16(block.data(), 0x20 + 2 * (8 * row + col), 256);
            } else if (a && b) {
                const int td = std::clamp(b->poc_in_frames - a->poc_in_frames, -128, 127);
                const int tb = poc_in_frames - a->poc_in_frames;
                const int reciprocal = (16384 + std::abs(td / 2)) / td;
                const int scaled = tb * reciprocal + 32;
                const int rounded = (scaled < 0 ? scaled - 63 : scaled) / 64;
                set_u16(block.data(), 0x20 + 2 * (8 * row + col), std::clamp(rounded, -1024, 1023));
            }
        }
        block[0xa0 + row] = static_cast<std::byte>(equal_poc);
    }
    return block;
}

static std::shared_ptr<GemBuffer> allocate_tiled_input(const std::shared_ptr<const DrmDevice> &device,
                                                       std::size_t capacity, std::size_t uv_offset)
{
    auto input = std::make_shared<GemBuffer>(device, capacity);
    auto cpu = input->map_cpu(GemBuffer::CpuAccess::write);
    // VIC writes the visible rectangle. Initialize the coded padding once.
    std::fill_n(cpu.data(), uv_offset, std::byte{16});
    std::fill_n(cpu.data() + uv_offset, capacity - uv_offset, std::byte{128});
    cpu.finish();
    return input;
}

std::shared_ptr<GemBuffer> NvencH264::allocate_prepared_input(const std::shared_ptr<const DrmDevice> &device,
                                                              const BlockLinear420 &layout)
{
    return allocate_tiled_input(device, reconstruction_size(layout), layout.uv_offset);
}

struct NvencH264::Workspace {
    Sizes sizes;
    Buffer config, status, packet, history, rate_control, colocated;
    std::shared_ptr<GemBuffer> tiled, private_reconstruction;
    NvencInputSlots<std::shared_ptr<GemBuffer>> inputs;
    std::shared_ptr<GemBuffer> padded_input;
    std::unique_ptr<Buffer> second_colocated, disposable_colocated;
    std::array<std::unique_ptr<Buffer>, 2> me;

    const Buffer &colocated_for(unsigned slot) const
    {
        return slot ? *second_colocated : colocated;
    }

    Workspace(const std::shared_ptr<const DrmDevice> &device,
              const std::shared_ptr<const EngineChannel> &channel, const BlockLinear420 &layout,
              std::size_t capacity, std::size_t uv_offset)
        : sizes(layout), config(device, channel, 2 * page, read), status(device, channel, page, write),
          packet(device, channel, align(sizes.packet_capacity, page), write),
          history(device, channel, align(sizes.history, page), write),
          rate_control(device, channel, page, write),
          colocated(device, channel, sizes.colocated, write),
          tiled(allocate_tiled_input(device, capacity, uv_offset)) {}

    void tile_cropped_uhd(Vic42 &vic, const std::shared_ptr<const DrmDevice> &device,
                         const std::shared_ptr<GemBuffer> &source, const Nv12Layout *source_layout,
                         const BlockLinear420 *decoded, const BlockLinear420 &visible)
    {
        const auto width = 16 * width_mb(visible);
        const auto height = 16 * height_mb(visible);
        const Nv12Layout linear{width, height, align(width, 256)};
        if (source_layout && source->size() < source_layout->size())
            throw std::invalid_argument("invalid cropped H.264 source buffer");
        if (!padded_input) {
            padded_input = std::make_shared<GemBuffer>(device, linear.size());
            const auto map = padded_input->map_cpu();
            const auto luma_bytes = linear.stride * linear.height;
            std::fill_n(map.data(), luma_bytes, std::byte{16});
            std::fill_n(map.data() + luma_bytes, linear.size() - luma_bytes, std::byte{128});
        }
        if (decoded) {
            // Read the complete macroblock rectangle straight into the final
            // upload buffer. Prediction can leave non-neutral samples outside
            // the SPS crop, so replace those samples before the coded upload.
            vic.detile_420(source, *decoded, padded_input, linear);
            auto output = padded_input->map_cpu();
            for (unsigned plane = 0; plane < 2; ++plane) {
                const auto black = plane ? std::byte{128} : std::byte{16};
                auto *base = output.data() + (plane ? linear.uv_offset() : 0);
                for (unsigned y = 0; y < (visible.height >> plane); ++y)
                    std::fill_n(base + y * linear.stride + visible.width, width - visible.width, black);
                for (unsigned y = visible.height >> plane; y < (height >> plane); ++y)
                    std::fill_n(base + y * linear.stride, width, black);
            }
            output.finish();
        } else {
            const auto input = source->map_cpu();
            const auto output = padded_input->map_cpu();
            for (unsigned plane = 0; plane < 2; ++plane) {
                const auto *from = input.data() + (plane ? source_layout->uv_offset() : source_layout->luma_offset);
                auto *to = output.data() + plane * linear.stride * linear.height;
                for (unsigned row = 0; row < (visible.height >> plane); ++row)
                    std::copy_n(from + row * source_layout->stride, visible.width, to + row * linear.stride);
            }
        }
        auto coded = visible;
        coded.width = width;
        coded.height = height;
        vic.tile_420(padded_input, linear, tiled, coded);
    }
};

NvencH264::NvencH264(std::shared_ptr<const DrmDevice> device, unsigned width, unsigned height, bool lossless_444,
                     std::optional<NvencH264RateControl> rate, std::shared_ptr<CodecPlacement> placement)
    : device_(std::move(device)), channel_(EngineChannel::open_nvenc(device_, std::move(placement))), sync_(device_->ioctl()),
      layout_(input_layout(width, height)),
      layout_444_(lossless_444 ? std::optional{lossless_layout(width, height)} : std::nullopt),
      rate_(validate_rate(rate, lossless_444)), workspace_(std::make_unique<Workspace>(device_, channel_, layout_,
          layout_444_ ? reconstruction_size(*layout_444_) : reconstruction_size(layout_),
          layout_444_ ? layout_444_->uv_offset : layout_.uv_offset))
{
    if (sync_.id() >= (1U << 10))
        throw std::invalid_argument("NVENC syncpoint is outside the supported gather range");
}

NvencH264::~NvencH264() = default;

bool NvencH264::valid_extent(unsigned width, unsigned height)
{
    return width >= min_width && width <= max_width &&
           height >= min_height && height <= max_height && (width | height) % 2 == 0;
}

static bool needs_coded_upload_padding(const BlockLinear420 &layout)
{
    return (layout.width > NvencH264::narrow_max_width || layout.height > NvencH264::narrow_max_height) &&
           ((layout.width | layout.height) % 16 != 0);
}

bool NvencH264::can_stage_cropped_nv12(const BlockLinear420 &source, const BlockLinear420 &visible)
{
    return needs_coded_upload_padding(visible) && source.format == Pixel420::nv12 && !source.vu_order &&
           source.width == align(visible.width, 16) && source.height == align(visible.height, 16);
}

bool NvencH264::can_retile_nv12(const BlockLinear420 &source, const BlockLinear420 &visible)
{
    return !needs_coded_upload_padding(visible) &&
           source.format == Pixel420::nv12 && !source.vu_order &&
           source.width >= visible.width && source.width <= align(visible.width, 16) &&
           source.height >= visible.height && source.height <= align(visible.height, 16);
}

BlockLinear420 NvencH264::input_layout(unsigned width, unsigned height)
{
    if (!valid_extent(width, height))
        throw std::invalid_argument("unsupported Xavier NVENC dimensions");
    const auto pitch = align(width, 64);
    return {width, height, pitch, 1, plane_bytes(pitch, height), false};
}

std::size_t NvencH264::reconstruction_size(const BlockLinear420 &layout)
{
    return layout.uv_offset + plane_bytes(layout.stride, align(layout.height, 16) / 2);
}

BlockLinear444 NvencH264::lossless_layout(unsigned width, unsigned height)
{
    if (!valid_extent(width, height))
        throw std::invalid_argument("unsupported lossless Xavier NVENC dimensions");
    const auto coded_width = align(width, 16), coded_height = align(height, 16);
    const auto pitch = align(coded_width, 64);
    return {coded_width, coded_height, pitch, 2 * coded_width, 1,
            plane_bytes(pitch, coded_height), Pixel444::nv24};
}

std::size_t NvencH264::reconstruction_size(const BlockLinear444 &layout)
{
    return layout.uv_offset + plane_bytes(layout.chroma_stride, layout.height);
}

NvencH264Result NvencH264::encode_idr(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                             NvencH264Source source_layout,
                                             const NvencIdrParameters &parameters,
                                             std::shared_ptr<GemBuffer> reconstruction)
{
    return encode(vic, std::move(source), source_layout, parameters, std::move(reconstruction), PictureType::idr);
}

NvencH264Result NvencH264::encode_p(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                          NvencH264Source source_layout,
                                          const NvencIdrParameters &parameters,
                                          std::shared_ptr<GemBuffer> reconstruction, const NvencInputPipeline *pipeline)
{
    return encode(vic, std::move(source), source_layout, parameters, std::move(reconstruction), PictureType::p, pipeline);
}

NvencH264Result NvencH264::encode_b(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                   NvencH264Source source_layout, const NvencIdrParameters &parameters,
                                   std::shared_ptr<GemBuffer> reconstruction)
{
    return encode(vic, std::move(source), source_layout, parameters, std::move(reconstruction), PictureType::b);
}

NvencH264Result NvencH264::encode(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                        NvencH264Source source_layout,
                                        const NvencIdrParameters &parameters,
                                        std::shared_ptr<GemBuffer> reconstruction, PictureType type, const NvencInputPipeline *pipeline)
{
    const bool predicted = type != PictureType::idr;
    const bool bidirectional = type == PictureType::b;
    const bool reordered = parameters.display_order.has_value();
    const auto &layout = layout_;
    const auto &sizes = workspace_->sizes;
    const auto &headers = parameters.headers;
    const auto *full = std::get_if<Linear444>(&source_layout);
    const auto *subsampled = std::get_if<Nv12Layout>(&source_layout);
    const auto *tiled_nv12 = std::get_if<BlockLinear420>(&source_layout);
    const auto *prepared = std::get_if<NvencH264PreparedInput>(&source_layout);
    const bool cropped_uhd = needs_coded_upload_padding(layout);
    if (!source || headers.lossless_444() != bool(layout_444_) || bool(full) != bool(layout_444_) ||
        (full && (full->width != layout_444_->width || full->height != layout_444_->height ||
                  full->format != Pixel444::nv24 || !headers.transform8x8 || parameters.qp)) ||
        (subsampled && (subsampled->width < layout.width || subsampled->height < layout.height ||
                        subsampled->width > 16 * width_mb(layout) || subsampled->height > 16 * height_mb(layout) ||
                        !parameters.qp || parameters.qp > 51)) ||
        (tiled_nv12 && ((!can_retile_nv12(*tiled_nv12, layout) && !can_stage_cropped_nv12(*tiled_nv12, layout)) ||
                        !parameters.qp || parameters.qp > 51)) ||
        headers.width != layout.width || headers.height != layout.height ||
        (parameters.idr_pic_id && *parameters.idr_pic_id > 65535))
        throw std::invalid_argument("picture is outside the qualified H.264 encode configuration");
    const auto extent = layout_444_ ? reconstruction_size(*layout_444_) : reconstruction_size(layout);
    if (prepared) {
        const auto &input = prepared->layout;
        if (!can_retile_nv12(input, layout) || input.width != layout.width ||
            input.height != layout.height || input.stride != layout.stride ||
            input.uv_stride() != layout.uv_stride() || input.block_height != layout.block_height ||
            input.uv_offset != layout.uv_offset || source->size() < extent ||
            !parameters.qp || parameters.qp > 51)
            throw std::invalid_argument("invalid prepared H.264 input layout");
    }
    const auto y_bytes = layout_444_ ? layout_444_->luma_size() : layout.luma_size();
    const auto uv_bytes = layout_444_ ? layout_444_->chroma_size() : layout.chroma_size();
    const auto uv_offset = layout_444_ ? layout_444_->uv_offset : layout.uv_offset;
    const auto uv_pitch = layout_444_ ? layout_444_->chroma_stride : layout.stride;
    const auto rate = validate_rate(parameters.rate ? parameters.rate : rate_, headers.lossless_444());
    if ((bidirectional && (!reordered || parameters.b_l0_references < 1 || parameters.b_l0_references > 2)) ||
        (parameters.poc_step != 2 && (!reordered || parameters.poc_step != 1)) ||
        (reordered ? parameters.ip_period < 2 || parameters.ip_period > 3 : parameters.ip_period != 1) ||
        (reordered && ((headers.profile_idc != 77 && !headers.high()) ||
                       headers.constrained_high || headers.poc_type != 0 ||
                       headers.poc_bits != 8 || headers.frame_number_bits != 8 ||
                       headers.max_references != 2 || headers.default_l0_references != 1 ||
                       *parameters.display_order >= max_ip_frames ||
                       (!predicted && *parameters.display_order != 0))))
        throw std::invalid_argument("unsupported reordered H.264 picture configuration");
    auto header_bytes = h264_headers(headers, parameters.packed);
    auto output = parameters.prefix.aud;
    if (!predicted) {
        output.insert(output.end(), header_bytes.begin(), header_bytes.end());
    } else {
        if (parameters.emit_packed_sps)
            output.insert(output.end(), parameters.packed.sps.begin(), parameters.packed.sps.end());
        if (parameters.emit_packed_pps)
            output.insert(output.end(), parameters.packed.pps.begin(), parameters.packed.pps.end());
    }
    output.insert(output.end(), parameters.prefix.sei.begin(), parameters.prefix.sei.end());
    // Packet storage must exist before hardware can advance the reference chain.
    output.reserve(output.size() + sizes.packet_capacity);
    const bool ip_compatible = reordered || ((headers.poc_type == 2 || headers.poc_bits == 8) &&
        headers.frame_number_bits == 8 && headers.max_references == 1 &&
        headers.default_l0_references == 1);

    std::lock_guard lock(mutex_);
    if (pending_input_)
        throw std::logic_error("NVENC session has an unresolved submission");
    if (index_ == std::numeric_limits<unsigned>::max())
        throw std::overflow_error("NVENC picture index exhausted");
    if (predicted && (!ip_compatible || !ip_sequence_ || active_headers_ != header_bytes ||
                      reordered_ != reordered || active_poc_step_ != parameters.poc_step ||
                      active_ip_period_ != parameters.ip_period || !anchor_ || !reconstruction ||
                      anchor_->backing == reconstruction || anchor_->backing == source ||
                      gop_frame_ >= max_ip_frames - 1))
        throw std::invalid_argument("inter picture requires a distinct reconstruction and active H.264 GOP");

    const unsigned frame = predicted ? gop_frame_ + 1 : 0;
    const unsigned poc = parameters.display_order.value_or(frame);
    if (reordered && predicted) {
        const unsigned future = anchor_->poc_in_frames;
        if (bidirectional) {
            if (!previous_anchor_ || previous_anchor_->backing == reconstruction ||
                previous_anchor_->backing == source || poc <= last_b_poc_ || poc >= future ||
                poc <= static_cast<unsigned>(previous_anchor_->poc_in_frames))
                throw std::invalid_argument("B picture requires two distinct anchors bracketing its display order");
        } else if (poc <= future || poc - future > parameters.ip_period) {
            throw std::invalid_argument("P picture display order must follow the previous H.264 anchor");
        }
    }

    const unsigned colocated_slot = predicted ? anchor_->colocated_slot ^ 1U : 0;
    NvencH264ReferenceList l0{}, l1{};
    if (predicted) {
        const NvencH264Reference latest{reordered ? anchor_->colocated_slot : 0, anchor_->poc_in_frames};
        if (bidirectional) {
            l0[0] = NvencH264Reference{previous_anchor_->colocated_slot, previous_anchor_->poc_in_frames};
            l1[0] = latest;
            if (parameters.b_l0_references == 2)
                l0[1] = latest;
        } else {
            l0[0] = latest;
        }
    }
    const unsigned next_idr = last_idr_ == 0 ? 1 : 0;
    unsigned idr = parameters.idr_pic_id.value_or(next_idr);
    if (!predicted && gop_frame_ == 0 && last_idr_ == idr) {
        if (!parameters.repair_repeated_idr_id)
            throw std::invalid_argument("consecutive H.264 IDRs must have distinct picture IDs");
        idr = next_idr;
    }

    auto &memory = *workspace_;
    if (!reconstruction) {
        if (!memory.private_reconstruction)
            memory.private_reconstruction = std::make_shared<GemBuffer>(device_, extent);
        reconstruction = memory.private_reconstruction;
    }
    if (reconstruction == source || reconstruction->size() < extent)
        throw std::invalid_argument("invalid H.264 reconstructed surface");
    auto reconstruction_use = reconstruction->access_.reserve();
    auto reconstructed = std::make_unique<ChannelMapping>(channel_, reconstruction, write);
    std::array<std::optional<BackingAccess::Reservation>, 2> reference_uses;
    std::array<std::unique_ptr<ChannelMapping>, 2> references;
    if (predicted) {
        reference_uses[0].emplace(anchor_->backing->access_.reserve());
        references[0] = std::make_unique<ChannelMapping>(channel_, anchor_->backing, read);
        if (bidirectional) {
            reference_uses[1].emplace(previous_anchor_->backing->access_.reserve());
            references[1] = std::make_unique<ChannelMapping>(channel_, previous_anchor_->backing, read);
            if (!memory.disposable_colocated)
                memory.disposable_colocated = std::make_unique<Buffer>(device_, channel_, sizes.colocated, write);
        }
        if (!memory.second_colocated)
            memory.second_colocated = std::make_unique<Buffer>(device_, channel_, sizes.colocated, write);
        for (auto &buffer : memory.me)
            if (!buffer)
                buffer = std::make_unique<Buffer>(device_, channel_, sizes.me, write);
        if (gop_frame_ == 0)
            memory.me[0]->fill(std::byte{0});
    }
    const bool can_pipeline = pipeline && subsampled && !full && !cropped_uhd && !reordered;
    auto *staged = memory.inputs.take(can_pipeline ? pipeline : nullptr, source);
    auto &slot = staged ? *staged : memory.tiled;
    auto input_pixels = prepared ? source : slot;
    if (input_pixels->poisoned())
        throw std::logic_error("NVENC input backing has an unresolved operation");
    auto tile_linear = [&](const std::shared_ptr<GemBuffer> &linear, Nv12Layout geometry,
                           const std::shared_ptr<GemBuffer> &dest) {
        vic.tile_420(linear, geometry, dest, layout, VicRect{0, 0, layout.width - 1, layout.height - 1});
    };
    if (!prepared && !staged) {
        if (full)
            vic.tile_444(std::move(source), *full, memory.tiled, *layout_444_);
        else if (cropped_uhd)
            memory.tile_cropped_uhd(vic, device_, source, subsampled, tiled_nv12, layout);
        else if (tiled_nv12)
            vic.blit_tiled_nv12(std::move(source), *tiled_nv12, memory.tiled, layout,
                                VicRect{0, 0, layout.width - 1, layout.height - 1});
        else
            tile_linear(source, *subsampled, memory.tiled);
    }
    auto input_use = input_pixels->access_.reserve();
    auto input = std::make_unique<ChannelMapping>(channel_, std::move(input_pixels), read);
    memory.status.fill(std::byte{0});
    make_setup(memory.config, layout, sizes, uv_pitch, parameters, idr, frame, poc,
               static_cast<unsigned>(type), l0, l1, rate);

    tegra::Gather gather(bidirectional ? 72 : 64);
    constexpr unsigned const_qp_control = 3 | (1U << 8) | (1U << 11) | (1U << 12);
    method(gather, 0x700, const_qp_control | (rate ? static_cast<unsigned>(rate->mode) << 24 : 0U));
    method(gather, 0x704, index_);
    method(gather, 0x200, 1);
    address(gather, 0x710, memory.config);
    address(gather, 0x718, memory.status);
    address(gather, 0x71c, memory.packet);
    address(gather, 0x720, memory.history);
    address(gather, 0x724, memory.rate_control);
    address(gather, 0x734, input->range(0, y_bytes), sector);
    const auto chroma = input->range(uv_offset, uv_bytes);
    address(gather, 0x740, chroma, sector);
    address(gather, 0x744, chroma, sector);
    if (predicted) {
        address(gather, 0x738, *memory.me[next_me_slot_ ^ 1U]);
        address(gather, 0x73c, *memory.me[next_me_slot_]);
        for (unsigned i = 0; i < references.size() && references[i]; ++i) {
            const unsigned slot = reordered ? (i ? previous_anchor_ : anchor_)->colocated_slot : 0;
            address(gather, 0x400 + 4 * slot, references[i]->range(0, y_bytes), sector);
            address(gather, 0x440 + 4 * slot, references[i]->range(uv_offset, uv_bytes), sector);
        }
        address(gather, 0x728, memory.colocated_for(anchor_->colocated_slot));
    }
    address(gather, 0x72c, bidirectional ? *memory.disposable_colocated : memory.colocated_for(colocated_slot));
    address(gather, 0x730, reconstructed->range(0, y_bytes), sector);
    address(gather, 0x74c, reconstructed->range(uv_offset, uv_bytes), sector);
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
    if (rate && (active_rate_ != rate || active_ip_period_ != parameters.ip_period || parameters.reset_rate))
        initialize_rate(memory.rate_control, *rate, parameters.ip_period);
    const auto next = select_nvenc_input(can_pipeline ? pipeline : nullptr);
    pending_input_ = std::move(input);
    pending_reconstruction_ = std::move(reconstructed);
    pending_references_ = std::move(references);
    try {
        if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit H.264 NVENC picture");
        memory.inputs.prepare(next, memory.tiled, slot, [&] {
            return std::make_unique<std::shared_ptr<GemBuffer>>(allocate_prepared_input(device_, layout));
        }, [&](auto &dest) {
            tile_linear(next.linear, next.layout, dest);
        });
        if (!sync_.wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("H.264 NVENC picture timed out");
    } catch (...) {
        input_use.poison();
        reconstruction_use.poison();
        for (auto &use : reference_uses)
            if (use)
                use->poison();
        throw;
    }

    pending_reconstruction_.reset();
    pending_references_ = {};
    auto report = memory.status.backing->map_cpu(GemBuffer::CpuAccess::read);
    const auto index = get_le(report.data(), 0);
    const auto code = get_le(report.data(), 4);
    const auto bits = get_le(report.data(), 8);
    const auto type_and_slices = get_le(report.data(), 16);
    const auto start = get_le(report.data(), 32);
    const auto end = get_le(report.data(), 36);
    const auto counts = get_le(report.data(), 40);
    const auto intra = counts & 0xffff;
    const auto inter = counts >> 16;
    const auto average_qp = get_le(report.data(), 20) >> 16;
    // The qualified Xavier path reports low status word 2 for valid output.
    if (index != index_ || (code != 0 && code != 2) || type_and_slices != (0x10000U | static_cast<unsigned>(type)) ||
        bits % 8 || bits / 8 < 5 || start || end != bits / 8 || end > sizes.packet_capacity ||
        intra + inter != sizes.macroblocks || (!predicted && inter) || average_qp > 51 || (full && average_qp))
        throw std::runtime_error("invalid NVENC packet status (index " + std::to_string(index) +
                                 ", status " + std::to_string(code) + ", bits " + std::to_string(bits) + ")");

    report.finish();
    auto payload = memory.packet.backing->map_cpu(GemBuffer::CpuAccess::read);
    const auto *data = reinterpret_cast<const unsigned char *>(payload.data());
    const unsigned prefix = data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1 ? 4 : 3;
    if ((prefix == 3 && (data[0] != 0 || data[1] != 0 || data[2] != 1)) ||
        end <= prefix + 1 || (data[prefix] & 0x9f) != (predicted ? 1U : 5U) || bool(data[prefix] & 0x60) == bidirectional)
        throw std::runtime_error("NVENC packet is missing the requested Annex B picture type");
    output.insert(output.end(), payload.data(), payload.data() + end);
    payload.finish();
    pending_input_.reset();
    active_rate_ = rate;
    ++index_;
    if (!predicted) {
        last_idr_ = idr;
        reordered_ = reordered;
        active_poc_step_ = parameters.poc_step;
        active_ip_period_ = parameters.ip_period;
        ip_sequence_ = ip_compatible;
        active_headers_ = ip_sequence_ ? std::move(header_bytes) : std::vector<std::byte>{};
    }
    next_me_slot_ = predicted ? next_me_slot_ ^ 1U : 1U;
    if (bidirectional) {
        last_b_poc_ = poc;
    } else {
        gop_frame_ = frame;
        last_b_poc_ = 0;
        if (reordered && predicted)
            previous_anchor_ = std::move(anchor_);
        else
            previous_anchor_.reset();
        if (ip_sequence_)
            anchor_ = ReferencePicture{std::move(reconstruction), colocated_slot, static_cast<std::int16_t>(poc)};
        else
            anchor_.reset();
    }
    return {std::move(output), intra, inter, average_qp};
}

}  // namespace tegra
