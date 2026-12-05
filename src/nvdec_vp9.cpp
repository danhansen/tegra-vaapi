#include "nvdec_vp9.hpp"
#include "vp9_header.hpp"
#include "vp9_probability.hpp"

#include <algorithm>
#include <cerrno>
#include <stdexcept>
#include <string>
#include <system_error>

namespace tegra {
namespace {

constexpr unsigned page = 4096, plane_alignment = 128 * 1024;
constexpr unsigned read = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr unsigned rw = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr unsigned sector = DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT;

constexpr unsigned probability_bytes = 3744, count_bytes = 16384, tile_bytes = 1792;

std::size_t align(std::size_t value, unsigned boundary)
{
    return (value + boundary - 1) & ~(static_cast<std::size_t>(boundary) - 1);
}

struct Geometry {
    unsigned width, height, aligned_height, sb_count, filter_bytes;

    explicit Geometry(const Vp9Keyframe &frame)
        : width(frame.width), height(frame.height), aligned_height(align(height, 64)),
          sb_count(align(width, 64) / 64 * (aligned_height / 64)), filter_bytes(0)
    {
        // Scratch after the above-filter offset is calibrated independently
        // for both supported geometries and both bit depths.
        if (width == 320 && height == 240 && frame.tile_columns_log2 == 0)
            filter_bytes = 282624;
        if (width == 1280 && height == 720 && frame.tile_columns_log2 == 2)
            filter_bytes = 876544;
        if (!filter_bytes || (frame.depth != 8 && frame.depth != 10) ||
            frame.tile_rows_log2 || frame.segmented || !frame.show_frame)
            throw std::invalid_argument("VP9 key frame outside the observed Xavier transport geometry");
    }

    BlockLinear420 layout(bool ten) const
    {
        const unsigned pitch = width * (ten ? 2 : 1);
        return {width, height, pitch, 4, align(pitch * align(height, 128), plane_alignment),
                false, ten ? Pixel420::p010 : Pixel420::nv12};
    }
};

struct Buffer {
    std::shared_ptr<GemBuffer> pixels;
    ChannelMapping map;

    Buffer(const std::shared_ptr<const DrmDevice> &device,
           const std::shared_ptr<EngineChannel> &channel, std::size_t bytes, unsigned flags)
        : pixels(std::make_shared<GemBuffer>(device, bytes)), map(channel, pixels, flags) {}

    BufferRange range() const { return map.range(0, pixels->size()); }

    void clear()
    {
        const auto data = pixels->map_cpu();
        std::fill_n(data.data(), pixels->size(), std::byte{0});
    }
};

void put(std::byte *data, unsigned offset, unsigned bytes, unsigned value)
{
    for (unsigned i = 0; i < bytes; ++i)
        data[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

unsigned word(const std::byte *data, unsigned offset)
{
    unsigned value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= std::to_integer<unsigned>(data[offset + i]) << (8 * i);
    return value;
}

void picture_setup(Buffer &setup, const Vp9Keyframe &frame, const Geometry &geometry, std::size_t length)
{
    const auto mapped = setup.pixels->map_cpu();
    auto *data = mapped.data();
    std::fill_n(data, setup.pixels->size(), std::byte{0});
    put(data, 0x30, 4, length);
    put(data, 0x40, 1, 3U << 2); // Tiled GOB16 selector.
    put(data, 0x44, 4, geometry.aligned_height * 912 / 256); // BSD control region.
    put(data, 0x60, 2, frame.width);
    put(data, 0x62, 2, frame.height);
    put(data, 0x64, 2, geometry.width); // Both firmware pitches count samples.
    put(data, 0x66, 2, geometry.width);
    put(data, 0x68, 1, 1 | (unsigned(frame.error_resilient) << 3));
    put(data, 0x70, 1, frame.filter_level);
    put(data, 0x71, 1, frame.filter_sharpness);
    put(data, 0x72, 1, frame.quantizer);
    put(data, 0x73, 1, frame.y_dc);
    put(data, 0x74, 1, frame.uv_ac);
    put(data, 0x75, 1, frame.uv_dc);
    put(data, 0x76, 1, !frame.quantizer && !frame.y_dc && !frame.uv_dc && !frame.uv_ac);
    put(data, 0x77, 1, frame.transform_mode);
    put(data, 0x7e, 1, frame.tile_columns_log2);
    put(data, 0x7f, 1, frame.tile_rows_log2);
    put(data, 0xe4, 1, frame.filter_deltas);
    for (unsigned i = 0; i < frame.ref_filter.size(); ++i)
        put(data, 0xe5 + i, 1, frame.ref_filter[i]);
    for (unsigned i = 0; i < frame.mode_filter.size(); ++i)
        put(data, 0xe9 + i, 1, frame.mode_filter[i]);
    put(data, 0xec, 4, geometry.aligned_height * 988 / 256); // Above-filter region.
    put(data, 0xf0, 4, frame.depth << 1);
}

void method(Gather &gather, unsigned reg, unsigned value)
{
    gather.append(0x10100002);
    gather.append(reg / 4);
    gather.append(value);
}

void bind(Gather &gather, unsigned reg, BufferRange range, unsigned flags = 0)
{
    gather.append(0x10100002);
    gather.append(reg / 4);
    gather.address(0, range, 8, flags);
}

}  // namespace

struct NvdecVp9::Workspace {
    const Geometry geometry;
    Buffer setup, probabilities, counters, tiles, status, mv_write, mv_read, segment_read, segment_write, filter;
    std::unique_ptr<Buffer> stream;

    Workspace(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel,
              Geometry config)
        : geometry(config), setup(device, channel, page, read), probabilities(device, channel, page, read),
          counters(device, channel, count_bytes, rw), tiles(device, channel, page, read),
          status(device, channel, page, rw),
          mv_write(device, channel, geometry.sb_count * 1024, rw),
          mv_read(device, channel, geometry.sb_count * 1024, rw),
          segment_read(device, channel, align(geometry.sb_count * 32, page), rw),
          segment_write(device, channel, align(geometry.sb_count * 32, page), rw),
          filter(device, channel, geometry.filter_bytes, rw)
    {}
};

struct NvdecVp9::Output {
    Buffer picture;

    Output(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel,
           BlockLinear420 layout)
        : picture(device, channel, layout.uv_offset + align(layout.chroma_size(), plane_alignment), rw) {}
};

NvdecVp9::NvdecVp9(std::shared_ptr<const DrmDevice> device)
    : device_(std::move(device)), channel_(std::make_shared<EngineChannel>(device_, 0xf0)),
      sync_(device_->ioctl())
{
    if (channel_->channel().version() != 0x19 ||
        !(channel_->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT) ||
        sync_.id() >= (1U << 10))
        throw std::invalid_argument("NVDEC channel does not match Xavier VP9 ABI");
}

NvdecVp9::~NvdecVp9() = default;

Vp9Decoded NvdecVp9::decode_keyframe(const std::vector<std::byte> &packet)
{
    if (packet.size() > 1572864 - page)
        throw std::invalid_argument("VP9 input exceeds the calibrated stream allocation");
    const auto frame = parse_vp9_keyframe(packet);
    const Geometry geometry(frame);
    const auto layout = geometry.layout(frame.depth == 10);
    const auto probabilities = vp9_keyframe_probabilities(packet);
    const auto payload = frame.header_bytes + frame.compressed_bytes;
    const auto length = packet.size() - payload;
    std::lock_guard lock(mutex_);
    if (pending_)
        throw std::logic_error("previous VP9 submission did not complete cleanly");
    if (!work_ || work_->geometry.width != geometry.width || work_->geometry.height != geometry.height) {
        work_.reset();
        work_ = std::make_unique<Workspace>(device_, channel_, geometry);
    }
    auto &work = *work_;
    const auto required = align(length + page, page);
    if (!work.stream || work.stream->pixels->size() < required) {
        work.stream.reset();
        work.stream = std::make_unique<Buffer>(device_, channel_, required, read);
    }
    auto output = std::make_unique<Output>(device_, channel_, layout);
    {
        const auto stream = work.stream->pixels->map_cpu();
        std::copy(packet.begin() + payload, packet.end(), stream.data());
        std::fill_n(stream.data() + length, page, std::byte{0});
        const auto table = work.probabilities.pixels->map_cpu();
        static_assert(Vp9ProbabilityTable{}.size() == probability_bytes);
        std::copy(probabilities.begin(), probabilities.end(), table.data());
        const auto tiles = work.tiles.pixels->map_cpu();
        std::fill_n(tiles.data(), tile_bytes, std::byte{0});
        for (unsigned i = 0; i < frame.tiles.size(); ++i) {
            put(tiles.data(), 4 * i, 2, frame.tiles[i].width_sb);
            put(tiles.data(), 4 * i + 2, 2, frame.tiles[i].height_sb);
        }
        put(tiles.data(), 0x6f4, 2, 9);
        put(tiles.data(), 0x6f6, 2, 1);
    }
    work.mv_read.clear();
    work.mv_write.clear();
    work.segment_read.clear();
    work.segment_write.clear();
    work.counters.clear();
    work.status.clear();
    picture_setup(work.setup, frame, geometry, length);

    Gather gather(68);
    method(gather, 0x200, 9); // VP9 application.
    method(gather, 0x400, 0x2059);
    bind(gather, 0x408, work.stream->range());
    bind(gather, 0x404, work.setup.range());
    bind(gather, 0x5c0, work.probabilities.range());
    bind(gather, 0x5c4, work.counters.range());
    bind(gather, 0x5d0, work.tiles.range());
    bind(gather, 0x424, work.status.range());
    bind(gather, 0x5d4, work.mv_write.range());
    bind(gather, 0x5d8, work.mv_read.range());
    bind(gather, 0x5c8, work.segment_read.range());
    bind(gather, 0x5cc, work.segment_write.range());
    bind(gather, 0x5dc, work.filter.range());
    const auto luma = output->picture.map.range(0, layout.luma_size());
    const auto chroma = output->picture.map.range(layout.uv_offset, layout.chroma_size());
    // A key frame has no references. Initialize all required relocation
    // slots to the current backing, as in the verified vendor submission.
    for (const unsigned image : {3, 0, 1, 2}) {
        bind(gather, 0x430 + image * 4, luma, sector);
        bind(gather, 0x474 + image * 4, chroma, sector);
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
    // Keep every DMA allocation private and alive until a verified completion.
    pending_ = std::move(output);
    if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
        throw std::system_error(errno, std::generic_category(), "submit NVDEC VP9 key frame");
    if (!sync_.wait(submit.syncpt.value, std::chrono::seconds(2)))
        throw std::runtime_error("NVDEC VP9 key-frame completion timed out");
    const auto status = work.status.pixels->map_cpu();
    const auto intra = word(status.data(), 16);
    const auto inter = word(status.data(), 20);
    const auto error = word(status.data(), 12);
    const auto slice_error = word(status.data(), 52);
    if (word(status.data(), 4) || error || slice_error || inter ||
        intra < geometry.width * geometry.height / 64 || intra > geometry.sb_count * 64)
        throw std::runtime_error("invalid NVDEC VP9 key-frame status: error=" + std::to_string(error) +
                                 " slice_error=" + std::to_string(slice_error) +
                                 " intra=" + std::to_string(intra) + " inter=" + std::to_string(inter));
    auto decoded = pending_->picture.pixels;
    pending_.reset();
    return {std::move(decoded), layout, intra};
}

}  // namespace tegra
