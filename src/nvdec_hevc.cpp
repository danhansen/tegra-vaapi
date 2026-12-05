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
        p.min_tb < 2 || p.max_tb > 5 || p.min_tb > p.max_tb || p.min_tb > p.min_cb ||
        p.transform_depth_inter > p.max_cb - p.min_tb || p.transform_depth_intra > p.max_cb - p.min_tb ||
        p.initial_qp < -6 * (static_cast<int>(p.depth) - 8) || p.initial_qp > 51 ||
        !p.default_l0 || p.default_l0 > 15 || !p.default_l1 || p.default_l1 > 15 ||
        p.qp_delta_depth > p.max_cb - p.min_cb || p.parallel_merge_log2 < 2 || p.parallel_merge_log2 > 4)
        throw std::invalid_argument("unsupported Xavier Main HEVC IDR settings");
    // This path expects first_slice_segment_in_pic_flag, PPS 0 and an I slice.
    if (stream.size() < 8 || stream.size() > 1572864 - page ||
        !std::equal(start_code.begin(), start_code.end(), stream.begin()) ||
        (std::to_integer<unsigned>(stream[4]) != 0x26 && std::to_integer<unsigned>(stream[4]) != 0x28) ||
        stream[5] != std::byte{1} || (stream[6] & std::byte{0xbc}) != std::byte{0xac})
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
                   (p.default_l1 << 11) | (static_cast<unsigned>(p.initial_qp + (static_cast<int>(p.depth) - 8) * 6) << 15) |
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

BlockLinear420 hevc_layout(unsigned depth)
{
    if (depth != 8 && depth != 10)
        throw std::invalid_argument("invalid HEVC output bit depth");
    return {1280, 720, depth == 10 ? 2560U : 1280U, 4,
            depth == 10 ? 1966080U : 1048576U, false, depth == 10 ? Pixel420::p010 : Pixel420::nv12};
}

}  // namespace

struct NvdecHevc::Workspace {
    Buffer setup, scaling, tiles, filter, motion, status;
    std::unique_ptr<Buffer> stream;

    Workspace(const std::shared_ptr<const DrmDevice> &device,
              const std::shared_ptr<EngineChannel> &channel)
        : setup(device, channel, page, rd), scaling(device, channel, page, rd),
          tiles(device, channel, page, rd), filter(device, channel, filter_bytes, rw),
          motion(device, channel, mv_slot_bytes * picture_slots, rw),
          status(device, channel, page, rw) {}
};

struct NvdecHevc::Output {
    Buffer buffer;

    Output(const std::shared_ptr<const DrmDevice> &device,
           const std::shared_ptr<EngineChannel> &channel, const BlockLinear420 &layout)
        : buffer(device, channel, allocation_size(layout), rw) {}

    static unsigned allocation_size(const BlockLinear420 &layout)
    {
        constexpr unsigned plane_alignment = 128 * 1024;
        const auto padded = (layout.chroma_size() + plane_alignment - 1) & ~(plane_alignment - 1);
        return layout.uv_offset + padded;
    }
};

NvdecHevc::NvdecHevc(std::shared_ptr<const DrmDevice> device, unsigned depth)
    : device_(std::move(device)), channel_(std::make_shared<EngineChannel>(device_, 0xf0)),
      sync_(device_->ioctl()), depth_(depth), layout_(hevc_layout(depth))
{
    if (channel_->channel().version() != 0x19 ||
        !(channel_->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT) ||
        sync_.id() >= (1U << 10))
        throw std::invalid_argument("NVDEC channel does not match the Xavier HEVC ABI");
    workspace_ = std::make_unique<Workspace>(device_, channel_);
    const auto memory = workspace_->tiles.pixels->map_cpu();
    // One tile spans the frame in HEVC coding-tree units.
    put(memory.data(), 0, ((layout_.width + 63U) / 64) | (((layout_.height + 63U) / 64) << 16));
}

NvdecHevc::~NvdecHevc() = default;

HevcDecodedIdr NvdecHevc::decode_idr(const HevcIdr &picture, const std::vector<std::byte> &annex_b)
{
    validate(picture, annex_b);
    if (picture.depth != depth_)
        throw std::invalid_argument("HEVC output bit depth changed within the session");
    std::lock_guard lock(mutex_);
    if (pending_)
        throw std::logic_error("NVDEC HEVC session has an unresolved submission");

    auto &work = *workspace_;
    const auto required = annex_b.size() + page;
    if (!work.stream || work.stream->pixels->size() < required) {
        work.stream.reset();
        work.stream = std::make_unique<Buffer>(device_, channel_, (required + page - 1) & ~(page - 1), rd);
    }
    auto output = std::make_unique<Output>(device_, channel_, layout_);
    {
        const auto memory = work.setup.pixels->map_cpu();
        std::fill_n(memory.data(), page, std::byte{0});
        pack(memory.data(), picture, annex_b.size());
    }
    {
        const auto memory = work.stream->pixels->map_cpu();
        std::copy(annex_b.begin(), annex_b.end(), memory.data());
        std::fill_n(memory.data() + annex_b.size(), page, std::byte{0});
    }
    {
        const auto memory = work.status.pixels->map_cpu();
        std::fill_n(memory.data(), page, std::byte{0});
    }

    Gather gather(140);
    method(gather, 0x400, 0x2057);
    method(gather, 0x200, 7);
    address(gather, 0x404, work.setup.all());
    address(gather, 0x408, work.stream->all());
    address(gather, 0x580, work.scaling.all());
    address(gather, 0x584, work.tiles.all());
    address(gather, 0x588, work.filter.all());
    address(gather, 0x414, work.motion.all());
    address(gather, 0x424, work.status.all());
    for (unsigned i = 0; i < picture_slots; ++i) {
        address(gather, 0x430 + i * 4, output->buffer.mapping.range(0, layout_.luma_size()), sector);
        address(gather, 0x474 + i * 4,
                output->buffer.mapping.range(layout_.uv_offset, layout_.chroma_size()), sector);
    }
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
    // Pin writable surfaces through completion. Never reuse scratch or an
    // output from an ambiguous or failed firmware submission in this session.
    pending_ = std::move(output);
    if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
        throw std::system_error(errno, std::generic_category(), "submit NVDEC HEVC IDR");
    if (!sync_.wait(submit.syncpt.value, std::chrono::seconds(2)))
        throw std::runtime_error("NVDEC HEVC IDR timed out");

    const auto report = work.status.pixels->map_cpu();
    const auto error = get(report.data(), 12);
    const auto intra = get(report.data(), 16);
    const auto inter = get(report.data(), 20);
    const auto slice_error = get(report.data(), 52);
    if (error || slice_error || inter || intra != (picture.width / 8) * (picture.height / 8))
        throw std::runtime_error("NVDEC HEVC status: intra=" + std::to_string(intra) +
                                 " inter=" + std::to_string(inter) + " error=" +
                                 std::to_string(error) + " slice_error=" + std::to_string(slice_error));
    auto completed = std::move(pending_);
    return {completed->buffer.pixels, layout_, intra};
}

}  // namespace tegra
