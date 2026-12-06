#include "nvdec_mpeg2.hpp"
#include "nvdec_status.hpp"

#include <algorithm>
#include <cerrno>
#include <stdexcept>
#include <string>
#include <system_error>

namespace tegra {
namespace {

constexpr unsigned page = 4096;
constexpr unsigned plane_alignment = 128 * 1024;
constexpr unsigned read = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr unsigned rw = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr unsigned sector = DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT;

bool is_vc1_version(MpegVersion version)
{
    return version == MpegVersion::vc1_advanced || version == MpegVersion::vc1_main ||
           version == MpegVersion::vc1_simple;
}

std::size_t align(std::size_t value, unsigned alignment)
{
    return (value + alignment - 1) & ~std::size_t(alignment - 1);
}

std::size_t stream_buffer_size(unsigned width, unsigned height)
{
    constexpr unsigned chunk = 512 * 1024;
    const auto coded_area = align(width, 16) * align(height, 16);
    return align(std::max<std::size_t>(3 * chunk, coded_area), chunk) + page;
}

BlockLinear420 progressive_layout(unsigned width, unsigned height, unsigned block_height = 4)
{
    BlockLinear420 layout{width, height, static_cast<unsigned>(align(width, 64)), block_height, 0, false};
    layout.uv_offset = align(layout.luma_size(), plane_alignment);
    return layout;
}

struct Buffer {
    std::shared_ptr<GemBuffer> pixels;
    ChannelMapping mapping;

    Buffer(const std::shared_ptr<const DrmDevice> &device,
           const std::shared_ptr<EngineChannel> &channel, std::size_t size, unsigned flags)
        : pixels(std::make_shared<GemBuffer>(device, size)), mapping(channel, pixels, flags) {}

    BufferRange range() const { return mapping.range(0, pixels->size()); }

    void clear() const
    {
        const auto map = pixels->map_cpu();
        std::fill_n(map.data(), pixels->size(), std::byte{0});
    }
};

struct MotionScratch {
    Buffer colocated, history, picture;

    MotionScratch(const std::shared_ptr<const DrmDevice> &device,
                  const std::shared_ptr<EngineChannel> &channel, unsigned width, unsigned height, bool vc1)
        : colocated(device, channel, align((vc1 ? 3U : 1U) *
              align(align((height + 15) / 16, 2) * ((width + 15) / 16) * 64, 256), page), rw),
          history(device, channel, align(vc1 ? vc1_history_bytes(width) : ((width + 15) / 16 + 17) * 256, page), rw),
          picture(device, channel, page, rw)
    {
        colocated.clear();
        history.clear();
        picture.clear();
    }
};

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

} // namespace

struct NvdecMpeg2::Workspace {
    const unsigned width, height;
    const MpegVersion version;
    Buffer setup, stream, histogram, status;
    std::optional<Buffer> slices;
    std::optional<MotionScratch> motion;

    Workspace(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel,
              const BlockLinear420 &layout, MpegVersion version)
        : width(layout.width), height(layout.height), version(version), setup(device, channel, page, read),
          stream(device, channel, stream_buffer_size(width, height), read),
          histogram(device, channel, page, rw), status(device, channel, page, rw)
    {
        if (version == MpegVersion::mpeg4 || is_vc1_version(version))
            motion.emplace(device, channel, width, height, is_vc1_version(version));
        if (version != MpegVersion::mpeg4) {
            const auto positions = is_vc1_version(version)
                ? ((width + 15) / 16) * ((height + 15) / 16) : max_slices(width, height);
            slices.emplace(device, channel, align(sizeof(std::uint32_t) * positions, page), rw);
        }
    }
};

struct Vc1Display {
    const bool use_luma;
    Buffer luma, chroma;

    Vc1Display(const std::shared_ptr<const DrmDevice> &device,
               const std::shared_ptr<EngineChannel> &channel, const BlockLinear420 &layout, bool use_luma)
        : use_luma(use_luma), luma(device, channel, align(layout.luma_size(), plane_alignment), rw),
          chroma(device, channel, align(layout.chroma_size(), plane_alignment), rw) {}
};

struct Mpeg2Backing {
    const EngineChannel *const owner;
    const MpegVersion version;
    Buffer picture;
    std::optional<Vc1Display> display;

    Mpeg2Backing(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel,
                 const BlockLinear420 &layout, MpegVersion version, const Vc1Picture *vc1 = nullptr)
        : owner(channel.get()), version(version),
          picture(device, channel, layout.uv_offset + align(layout.chroma_size(), plane_alignment), rw)
    {
        if (vc1 && vc1->transforms_display())
            display.emplace(device, channel, layout, vc1->reduced_range || vc1->luma_range.has_value());
    }
};

bool Mpeg2Decoded::poisoned() const
{
    return backing_->picture.pixels->poisoned();
}

void Mpeg2Decoded::blit(Vic42 &vic, Linear420View destination, Pixel420 format,
                      std::optional<VicRect> region, VicTransform transform) const
{
    if (const auto &display = backing_->display) {
        auto planes = layout;
        planes.uv_offset = 0;
        const auto &luma = display->use_luma ? display->luma : backing_->picture;
        vic.blit_tiled_420(luma.pixels, display->chroma.pixels, planes, std::move(destination), format, region, transform);
    } else {
        vic.blit_tiled_420(backing_->picture.pixels, {}, layout, std::move(destination), format, region, transform);
    }
}

void Mpeg2Decoded::detile(Vic42 &vic, const std::shared_ptr<GemBuffer> &destination, Nv12Layout target,
                         std::optional<VicRect> region) const
{
    blit(vic, {target, destination}, layout.format, region, {});
}

bool NvdecMpeg2::supports_extent(unsigned width, unsigned height)
{
    return width >= min_width && width <= max_width && height >= min_height && height <= max_height &&
           width % 2 == 0 && height % 2 == 0;
}

unsigned NvdecMpeg2::max_slices(unsigned width, unsigned height)
{
    return supports_extent(width, height) ? ((width + 15) / 16) * mpeg2_frame_slice_rows(height) : 0;
}

std::size_t NvdecMpeg2::max_payload_bytes(unsigned width, unsigned height)
{
    return supports_extent(width, height) ? stream_buffer_size(width, height) - page - mpeg2_eos_bytes : 0;
}

std::size_t NvdecMpeg2::max_mpeg4_payload_bytes(unsigned width, unsigned height)
{
    return supports_mpeg4_extent(width, height) ? stream_buffer_size(width, height) - page - mpeg2_eos_bytes : 0;
}

std::size_t NvdecMpeg2::max_vc1_payload_bytes(unsigned width, unsigned height)
{
    return vc1_extent(width, height) ? stream_buffer_size(width, height) - page - 4 - mpeg2_eos_bytes : 0;
}

NvdecMpeg2::NvdecMpeg2(std::shared_ptr<const DrmDevice> device)
    : device_(std::move(device)), channel_(std::make_shared<EngineChannel>(device_, 0xf0)),
      sync_(device_->ioctl())
{
    if (channel_->channel().version() != 0x19 ||
        !(channel_->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT) ||
        sync_.id() >= (1U << 10))
        throw std::invalid_argument("NVDEC channel does not match the Xavier MPEG-2 ABI");
}

NvdecMpeg2::~NvdecMpeg2() = default;

Mpeg2Decoded NvdecMpeg2::decode(const Mpeg2Picture &picture, const Mpeg2SliceStream &stream,
                               const Mpeg2Decoded *forward, const Mpeg2Decoded *backward)
{
    if (picture.structure != Mpeg2Structure::frame || !supports_extent(picture.width, picture.height) ||
        stream.bytes.size() > max_payload_bytes(picture.width, picture.height) + mpeg2_eos_bytes ||
        stream.offsets.size() > max_slices(picture.width, picture.height))
        throw std::invalid_argument("invalid MPEG frame and stream extent");
    const auto layout = progressive_layout(picture.width, picture.height);
    const auto setup = mpeg2_picture_setup(picture, stream, layout.stride);
    std::lock_guard lock(mutex_);
    return submit_picture(picture.version, picture.type, layout, setup, stream.bytes, stream.offsets,
                          {forward, backward});
}

Mpeg2Decoded NvdecMpeg2::decode_fields(const Mpeg2Picture &first, const Mpeg2SliceStream &first_stream,
                                      const Mpeg2Picture &second, const Mpeg2SliceStream &second_stream,
                                      const Mpeg2Decoded *forward, const Mpeg2Decoded *backward)
{
    if (first.structure == Mpeg2Structure::frame || second.structure == Mpeg2Structure::frame ||
        first.structure == second.structure || first.version != MpegVersion::mpeg2 || second.version != first.version ||
        first.width != second.width || first.height != second.height || !supports_extent(first.width, first.height) ||
        (first.type != second.type && !(first.type == 1 && second.type == 2)))
        throw std::invalid_argument("incompatible MPEG-2 field pair");
    const auto capacity = max_payload_bytes(first.width, first.height) + mpeg2_eos_bytes;
    const auto max_field_slices = max_slices(first.width, first.height) / 2;
    if (first_stream.bytes.size() > capacity || second_stream.bytes.size() > capacity ||
        first_stream.offsets.size() > max_field_slices || second_stream.offsets.size() > max_field_slices)
        throw std::invalid_argument("invalid MPEG-2 field stream extent");
    const auto layout = progressive_layout(first.width, first.height);
    const auto first_config = mpeg2_picture_setup(first, first_stream, layout.stride);
    const auto second_config = mpeg2_picture_setup(second, second_stream, layout.stride, true);
    const std::array<const Mpeg2Decoded *, 2> refs{forward, backward};
    std::lock_guard lock(mutex_);
    auto half = submit_picture(first.version, first.type, layout, first_config, first_stream.bytes,
                               first_stream.offsets, refs);
    // An initial I/P pair can predict the second field from the first field
    // in the destination. It has the dependency requirements of the pair.
    try {
        return submit_picture(first.version, first.type, layout, second_config, second_stream.bytes,
                              second_stream.offsets, refs, std::move(half.backing_));
    } catch (...) {
        needs_intra_ = true;
        throw;
    }
}

Mpeg2Decoded NvdecMpeg2::decode(const Mpeg4Picture &picture, const std::byte *vop, std::size_t vop_size,
                               const Mpeg2Decoded *forward, const Mpeg2Decoded *backward)
{
    if (!supports_mpeg4_extent(picture.width, picture.height) ||
        vop_size > max_mpeg4_payload_bytes(picture.width, picture.height))
        throw std::invalid_argument("MPEG-4 VOP exceeds the qualified transport extent");
    const auto layout = progressive_layout(picture.width, picture.height);
    const auto stream = mpeg4_vop_stream(vop, vop_size);
    std::lock_guard lock(mutex_);
    auto timing = mpeg4_timing_;
    if (!work_ || work_->version != MpegVersion::mpeg4)
        timing = {};
    const auto setup = mpeg4_picture_setup(timing.normalize(picture), stream.size(), layout.stride);
    auto result = submit_picture(MpegVersion::mpeg4, picture.type + 1, layout, setup, stream, {}, {forward, backward});
    mpeg4_timing_ = timing;
    return result;
}

Mpeg2Decoded NvdecMpeg2::decode(const Vc1Picture &picture, const std::vector<std::byte> &annex_b,
                               const Mpeg2Decoded *forward, const Mpeg2Decoded *backward)
{
    if (!vc1_extent(picture.width, picture.height) ||
        annex_b.size() > max_vc1_payload_bytes(picture.width, picture.height))
        throw std::invalid_argument("invalid VC-1 frame or stream extent");
    const auto layout = progressive_layout(picture.width, picture.height, 1);
    const auto stream = vc1_frame_stream(annex_b, picture.profile);
    const auto setup = vc1_picture_setup(picture, stream, layout.stride);
    std::lock_guard lock(mutex_);
    const auto version = picture.profile == Vc1Profile::advanced ? MpegVersion::vc1_advanced
        : picture.profile == Vc1Profile::main ? MpegVersion::vc1_main : MpegVersion::vc1_simple;
    auto display = picture.transforms_display() ? std::make_shared<Mpeg2Backing>(device_, channel_, layout, version, &picture) : nullptr;
    return submit_picture(version, picture.type, layout, setup, stream.bytes, stream.offsets,
                          {forward, backward}, std::move(display));
}

Mpeg2Decoded NvdecMpeg2::decode_fields(const Vc1Picture &picture, const std::vector<std::byte> &first,
                                      const std::vector<std::byte> &second,
                                      const Mpeg2Decoded *forward, const Mpeg2Decoded *backward)
{
    const auto limit = max_vc1_payload_bytes(picture.width, picture.height);
    if (!picture.interlace || picture.profile != Vc1Profile::advanced ||
        first.size() < 5 || first.size() > limit || second.size() > limit ||
        (first[4] & std::byte{0xc0}) != std::byte{0xc0})
        throw std::invalid_argument("invalid VC-1 field pair");
    const auto layout = progressive_layout(picture.width, picture.height, 1);
    const auto first_stream = vc1_frame_stream(first, picture.profile);
    const auto second_stream = vc1_frame_stream(second, picture.profile, true);
    const auto first_setup = vc1_picture_setup(picture, first_stream, layout.stride);
    const auto second_setup = vc1_picture_setup(picture, second_stream, layout.stride);

    constexpr auto version = MpegVersion::vc1_advanced;
    const std::array<const Mpeg2Decoded *, 2> refs{forward, backward};
    std::lock_guard lock(mutex_);
    auto display = picture.transforms_display() ? std::make_shared<Mpeg2Backing>(device_, channel_, layout, version, &picture) : nullptr;
    auto half = submit_picture(version, picture.type, layout, first_setup, first_stream.bytes,
                               first_stream.offsets, refs, std::move(display));
    try {
        return submit_picture(version, picture.type, layout, second_setup, second_stream.bytes,
                              second_stream.offsets, refs, std::move(half.backing_));
    } catch (...) {
        needs_intra_ = true;
        throw;
    }
}

Mpeg2Decoded NvdecMpeg2::submit_picture(MpegVersion version, unsigned type, const BlockLinear420 &layout,
                                       const Mpeg2FirmwareSetup &setup, const std::vector<std::byte> &stream,
                                       const std::vector<std::uint32_t> &offsets,
                                       const std::array<const Mpeg2Decoded *, 2> &references,
                                       std::shared_ptr<const Mpeg2Backing> output)
{
    if (pending_)
        throw std::logic_error("MPEG decoder has an unresolved submission");

    const bool intra = type == 1, bidirectional = type == 3;
    const bool bi = is_vc1_version(version) && type == 4;
    const bool is_mpeg4 = version == MpegVersion::mpeg4;
    const bool changes_sequence = !work_ || work_->width != layout.width || work_->height != layout.height ||
        work_->version != version;
    if ((!intra && !bi && (needs_intra_ || changes_sequence || !references[0])) ||
        (bi && references[0]) || bidirectional != (references[1] != nullptr))
        throw std::invalid_argument("MPEG picture does not have the required anchors");
    std::array<std::shared_ptr<const Mpeg2Backing>, 2> anchors;
    std::vector<BackingAccess::Reservation> uses;
    uses.reserve(anchors.size());
    for (unsigned i = 0; i < references.size(); ++i) {
        if (!references[i])
            continue;
        anchors[i] = references[i]->backing_;
        if (anchors[i]->owner != channel_.get() || anchors[i]->version != version ||
            !references[i]->anchor_ || references[i]->poisoned() ||
            references[i]->layout.width != layout.width || references[i]->layout.height != layout.height)
            throw std::invalid_argument("MPEG anchor is not usable on this channel");
        if (i == 0 || anchors[i] != anchors[0])
            uses.push_back(anchors[i]->picture.pixels->access_.reserve());
    }

    auto replacement = changes_sequence ? std::make_unique<Workspace>(device_, channel_, layout, version) : nullptr;
    auto &work = replacement ? *replacement : *work_;
    if (!output)
        output = std::make_shared<Mpeg2Backing>(device_, channel_, layout, version);
    {
        const auto config = work.setup.pixels->map_cpu();
        std::copy(setup.begin(), setup.end(), config.data());
        std::fill_n(config.data() + setup.size(), page - setup.size(), std::byte{0});
        const auto coded = work.stream.pixels->map_cpu();
        std::copy(stream.begin(), stream.end(), coded.data());
        std::fill_n(coded.data() + stream.size(), page, std::byte{0});
    }
    if (work.slices) {
        const auto table = work.slices->pixels->map_cpu();
        std::fill_n(table.data(), work.slices->pixels->size(), std::byte{0});
        for (std::size_t i = 0; i < offsets.size(); ++i)
            for (unsigned byte = 0; byte < 4; ++byte)
                table.data()[4 * i + byte] = static_cast<std::byte>(offsets[i] >> (8 * byte));
    }
    work.histogram.clear();
    work.status.clear();

    const bool is_vc1 = is_vc1_version(version);
    const auto codec = is_vc1 ? 2U : static_cast<unsigned>(version);
    const auto words = is_vc1 ? 56U : is_mpeg4 ? 53U : 47U;
    Gather gather(words + (output->display ? 6 : 0));
    if (is_vc1)
        method(gather, 0x200, codec);
    method(gather, 0x400, 0x2050 | codec);
    if (!is_vc1) {
        method(gather, 0x40c, picture_index_);
        method(gather, 0x200, is_mpeg4 ? 4 : 1);
    }
    bind(gather, 0x404, work.setup.range());
    bind(gather, 0x408, work.stream.range());
    if (is_vc1)
        method(gather, 0x40c, picture_index_);
    if (work.slices)
        bind(gather, 0x410, work.slices->range());
    if (work.motion) {
        bind(gather, 0x414, work.motion->colocated.range());
        bind(gather, 0x418, work.motion->history.range());
    }
    bind(gather, 0x420, work.histogram.range());
    if (work.motion)
        bind(gather, 0x4b8, work.motion->picture.range());
    bind(gather, 0x424, work.status.range());
    const auto bind_picture = [&](unsigned slot, const Mpeg2Backing &source) {
        const auto &map = source.picture.mapping;
        bind(gather, 0x430 + 4 * slot, map.range(0, layout.luma_size()), sector);
        bind(gather, 0x474 + 4 * slot, map.range(layout.uv_offset, layout.chroma_size()), sector);
    };
    bind_picture(0, *output);
    bind_picture(1, anchors[0] ? *anchors[0] : *output);
    bind_picture(2, anchors[1] ? *anchors[1] : !is_mpeg4 && anchors[0] ? *anchors[0] : *output);
    // The transform output must never replace the unscaled reference.
    if (output->display) {
        bind(gather, 0x428, output->display->luma.mapping.range(0, layout.luma_size()), sector);
        bind(gather, 0x42c, output->display->chroma.mapping.range(0, layout.chroma_size()), sector);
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

    if (replacement)
        work_ = std::move(replacement);
    pending_ = std::move(output);
    pending_anchors_ = std::move(anchors);
    NvdecStatus report{};
    try {
        if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit NVDEC MPEG picture");
        if (!sync_.wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("NVDEC MPEG completion timed out");
        const auto status = work.status.pixels->map_cpu();
        report = NvdecStatus::read(status.data());
        report.require_writeback();
    } catch (...) {
        for (auto &use : uses)
            use.poison();
        throw;
    }

    ++picture_index_;
    pending_anchors_.fill(nullptr);
    // Status counts macroblocks in the frame extent, excluding an interlaced
    // sequence's optional padded slice row.
    const auto blocks = ((layout.width + 15) / 16) * ((layout.height + 15) / 16);
    if (report.failed() || report.macroblocks != blocks) {
        needs_intra_ = true;
        pending_.reset();
        work_.reset();
        throw std::runtime_error("invalid NVDEC MPEG status: macroblocks=" + std::to_string(report.macroblocks) +
                                 " mb_errors=" + std::to_string(report.macroblock_errors) +
                                 " error=" + std::to_string(report.error) +
                                 " slice_error=" + std::to_string(report.slice_error));
    }
    needs_intra_ = bi && (needs_intra_ || changes_sequence);
    return {std::move(pending_), layout, !bidirectional && !bi};
}

} // namespace tegra
