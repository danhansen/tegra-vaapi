#include "nvdec_hevc.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <stdexcept>
#include <string>
#include <system_error>

namespace tegra {
namespace {

// This first transport qualification uses the observed 1280x720 Xavier
// HEVC workspace. The setup offsets are in 256-byte units.
constexpr unsigned sao_offset = 0x720, bsd_offset = 0x4020;
constexpr unsigned filter_above_offset = 0x4104, sao_above_offset = 0xe814;
constexpr unsigned slice_edge_offset = 0x11514, filter_bytes = 18161664;
constexpr unsigned mv_slot_bytes = 61440, picture_slots = 17, page = 4096;
constexpr unsigned rd = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr unsigned rw = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr auto sector = DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT;
static_assert(filter_bytes >= slice_edge_offset * 256 + 3072);

struct Buffer {
    std::shared_ptr<GemBuffer> pixels;
    ChannelMapping mapping;

    Buffer(const std::shared_ptr<const DrmDevice> &device,
           const std::shared_ptr<EngineChannel> &channel, unsigned bytes, unsigned flags)
        : pixels(std::make_shared<GemBuffer>(device, bytes)), mapping(channel, pixels, flags) {}

    BufferRange all() const { return mapping.range(0, pixels->size()); }
};

void put(std::byte *bytes, unsigned offset, unsigned value)
{
    for (unsigned b = 0; b < 4; ++b)
        bytes[offset + b] = static_cast<std::byte>(value >> (b * 8));
}

unsigned get(const std::byte *bytes, unsigned offset)
{
    unsigned value = 0;
    for (unsigned b = 0; b < 4; ++b)
        value |= std::to_integer<unsigned>(bytes[offset + b]) << (b * 8);
    return value;
}

void method(Gather &gather, unsigned reg, unsigned value)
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

void validate(const HevcIdr &p, const std::vector<std::byte> &stream)
{
    constexpr std::array start_code{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
    if (p.width != 1280 || p.height != 720 || (p.depth != 8 && p.depth != 10) || p.min_cb < 3 || p.max_cb != 6 || p.min_cb > p.max_cb ||
        p.min_tb < 2 || p.max_tb > 5 || p.min_tb > p.max_tb ||
        p.transform_depth_inter > 4 || p.transform_depth_intra > 4 ||
        p.initial_qp > 51 || !p.default_l0 || p.default_l0 > 15 || !p.default_l1 || p.default_l1 > 15 ||
        p.qp_delta_depth > 3 || p.parallel_merge_log2 < 2 || p.parallel_merge_log2 > 4)
        throw std::invalid_argument("unsupported Xavier Main HEVC IDR settings");
    if (stream.size() < 7 || stream.size() > 1572864 - page ||
        !std::equal(start_code.begin(), start_code.end(), stream.begin()) ||
        (std::to_integer<unsigned>(stream[4]) != 0x26 && std::to_integer<unsigned>(stream[4]) != 0x28) ||
        stream[5] != std::byte{1} || (stream[6] & std::byte{0x80}) == std::byte{0})
        throw std::invalid_argument("expected a single base-layer HEVC IDR slice with a four-byte start code");
    constexpr std::array next_nal{std::byte{0}, std::byte{0}, std::byte{1}};
    if (std::search(stream.begin() + 6, stream.end(), next_nal.begin(), next_nal.end()) != stream.end())
        throw std::invalid_argument("additional HEVC NAL units are outside the IDR qualification");
}

void pack(std::byte *out, const HevcIdr &p, unsigned stream_bytes)
{
    // C5B0 nvdec_hevc_pic_s. Encryption, reference lists and scaling
    // matrices remain zero for this single independent Main IDR.
    put(out, 0x30, stream_bytes);
    // Selector one preserves Main10 samples instead of downconverting.
    put(out, 0x40, (3U << 2) | (1U << 8) | (unsigned(p.depth == 10) << 16));
    put(out, 0x44, p.width);
    put(out, 0x48, p.width);
    put(out, 0x4c, mv_slot_bytes / 256);
    put(out, 0x50, sao_offset);
    put(out, 0x54, bsd_offset);
    put(out, 0x58, p.width | (p.height << 16));
    put(out, 0x5c, 1 | (p.depth << 4) | (p.depth << 8) | (p.min_cb << 12) | (p.max_cb << 16) |
                   (p.min_tb << 20) | (p.max_tb << 24));
    put(out, 0x60, p.transform_depth_inter | (p.transform_depth_intra << 3) |
                   (unsigned(p.sao) << 8) | (unsigned(p.temporal_mvp) << 27) |
                   (unsigned(p.smooth_intra) << 28));
    put(out, 0x64, (unsigned(p.sign_data_hiding) << 5) | (p.default_l0 << 7) |
                   (p.default_l1 << 11) | ((p.initial_qp + (p.depth - 8) * 6) << 15) |
                   (unsigned(p.qp_delta) << 24) | (p.qp_delta_depth << 25));
    put(out, 0x6c, (unsigned(p.weighted_pred) << 1) | (unsigned(p.entropy_sync) << 5) |
                   (unsigned(p.loop_filter_across_slices) << 17) | (p.parallel_merge_log2 << 22));
    put(out, 0xb4, 1 | (1U << 8) | (2U << 24)); // IDR, IRAP, DPB slot zero, no dithering.
    // Xavier reference setup uses these extra above-region offsets even
    // for ordinary 4:2:0 picture data.
    put(out, 0xe0, 2);
    put(out, 0xf0, filter_above_offset);
    put(out, 0xf4, sao_above_offset);
    put(out, 0xf8, 1U << 16); // Firmware error-recovery start position.
    put(out, 0x100, 1U << 6); // Xavier picture-level setup.
    put(out, 0x104, slice_edge_offset);
}

}  // namespace

HevcDecodedIdr decode_hevc_idr(std::shared_ptr<const DrmDevice> device,
                                    const HevcIdr &picture, const std::vector<std::byte> &annex_b)
{
    validate(picture, annex_b);
    const bool main10 = picture.depth == 10;
    const unsigned pitch = picture.width * (main10 ? 2 : 1);
    const unsigned uv_offset = main10 ? 1966080 : 1048576;
    const BlockLinear420 layout{picture.width, picture.height, pitch, 4, uv_offset, false};
    const auto channel = std::make_shared<EngineChannel>(device, 0xf0);
    Syncpoint sync(device->ioctl());
    if (channel->channel().version() != 0x19 ||
        !(channel->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT) ||
        sync.id() >= (1U << 10))
        throw std::invalid_argument("NVDEC channel does not match the Xavier HEVC ABI");
    Buffer setup(device, channel, page, rd);
    Buffer stream(device, channel, annex_b.size() + page, rd);
    Buffer scaling(device, channel, page, rd);
    Buffer tiles(device, channel, page, rd);
    Buffer filter(device, channel, filter_bytes, rw);
    Buffer motion(device, channel, mv_slot_bytes * picture_slots, rw);
    Buffer status(device, channel, page, rw);
    constexpr unsigned plane_alignment = 128 * 1024;
    const auto chroma_allocation = (layout.chroma_size() + plane_alignment - 1) & ~(plane_alignment - 1);
    Buffer output(device, channel, layout.uv_offset + chroma_allocation, rw);

    {
        const auto memory = setup.pixels->map_cpu();
        std::fill_n(memory.data(), page, std::byte{0});
        pack(memory.data(), picture, annex_b.size());
    }
    {
        const auto memory = stream.pixels->map_cpu();
        std::copy(annex_b.begin(), annex_b.end(), memory.data());
        std::fill_n(memory.data() + annex_b.size(), page, std::byte{0});
    }
    {
        const auto memory = tiles.pixels->map_cpu();
        // One tile spans the frame in HEVC coding-tree units.
        put(memory.data(), 0, ((picture.width + 63U) / 64) |
                              (((picture.height + 63U) / 64) << 16));
    }

    Gather gather(140);
    method(gather, 0x400, 0x2057);
    method(gather, 0x200, 7);
    address(gather, 0x404, setup.all());
    address(gather, 0x408, stream.all());
    address(gather, 0x580, scaling.all());
    address(gather, 0x584, tiles.all());
    address(gather, 0x588, filter.all());
    address(gather, 0x414, motion.all());
    address(gather, 0x424, status.all());
    for (unsigned i = 0; i < picture_slots; ++i) {
        address(gather, 0x430 + i * 4, output.mapping.range(0, layout.luma_size()), sector);
        address(gather, 0x474 + i * 4,
                output.mapping.range(layout.uv_offset, layout.chroma_size()), sector);
    }
    method(gather, 0x300, 0x100);
    gather.append(0x20000001);
    gather.append((1U << 10) | sync.id());

    drm_tegra_submit_cmd command{};
    command.type = DRM_TEGRA_SUBMIT_CMD_GATHER_UPTR;
    command.gather_uptr.words = gather.words().size();
    drm_tegra_channel_submit submit{};
    submit.context = channel->channel().id();
    submit.num_bufs = gather.relocations().size();
    submit.num_cmds = 1;
    submit.gather_data_words = command.gather_uptr.words;
    submit.bufs_ptr = reinterpret_cast<std::uintptr_t>(gather.relocations().data());
    submit.cmds_ptr = reinterpret_cast<std::uintptr_t>(&command);
    submit.gather_data_ptr = reinterpret_cast<std::uintptr_t>(gather.words().data());
    submit.syncpt.id = sync.id();
    submit.syncpt.increments = 1;
    // All GEM storage is private to this one-shot submission. The kernel
    // retains submitted objects on an ambiguous completion until retirement.
    if (device->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
        throw std::system_error(errno, std::generic_category(), "submit NVDEC HEVC IDR");
    if (!sync.wait(submit.syncpt.value, std::chrono::seconds(2)))
        throw std::runtime_error("NVDEC HEVC IDR timed out");

    const auto report = status.pixels->map_cpu();
    const auto error = get(report.data(), 12);
    const auto intra = get(report.data(), 16);
    const auto inter = get(report.data(), 20);
    const auto slice_error = get(report.data(), 52);
    if (error || slice_error || inter || intra != (picture.width / 8) * (picture.height / 8))
        throw std::runtime_error("NVDEC HEVC status: intra=" + std::to_string(intra) +
                                 " inter=" + std::to_string(inter) + " error=" +
                                 std::to_string(error) + " slice_error=" + std::to_string(slice_error));
    return {output.pixels, layout, intra};
}

}  // namespace tegra
