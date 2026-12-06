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
constexpr unsigned stream_bytes = 1576960, plane_bytes = 128 * 1024;
constexpr unsigned read = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr unsigned rw = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr unsigned sector = DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT;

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
    Buffer setup, stream, slices, histogram, status;

    Workspace(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel)
        : setup(device, channel, page, read), stream(device, channel, stream_bytes, read),
          slices(device, channel, page, rw), histogram(device, channel, page, rw),
          status(device, channel, page, rw) {}
};

struct Mpeg2Backing {
    const EngineChannel *const owner;
    Buffer picture;

    Mpeg2Backing(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel)
        : owner(channel.get()), picture(device, channel, 2 * plane_bytes, rw) {}
};

bool Mpeg2Decoded::poisoned() const
{
    return backing_->picture.pixels->poisoned();
}

void Mpeg2Decoded::detile(Vic42 &vic, const std::shared_ptr<GemBuffer> &destination, Nv12Layout target,
                         std::optional<VicRect> region) const
{
    vic.detile_420(backing_->picture.pixels, layout, destination, target, region);
}

bool NvdecMpeg2::supports_extent(unsigned width, unsigned height)
{
    return width == 320 && height == 240;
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
    if (!supports_extent(picture.width, picture.height) || !picture.frame_pred_frame_dct ||
        stream.bytes.size() > stream_bytes - page ||
        stream.offsets.size() > page / sizeof(std::uint32_t))
        throw std::invalid_argument("MPEG-2 picture exceeds the qualified progressive transport layout");
    const BlockLinear420 layout{picture.width, picture.height, 320, 4, plane_bytes, false};
    const auto setup = mpeg2_progressive_setup(picture, stream, layout.stride);

    std::lock_guard lock(mutex_);
    if (pending_)
        throw std::logic_error("MPEG-2 decoder has an unresolved submission");

    const bool intra = picture.type == 1, bidirectional = picture.type == 3;
    if ((needs_intra_ && !intra) || (!intra && !forward) || (bidirectional != (backward != nullptr)))
        throw std::invalid_argument("MPEG-2 picture does not have the required anchors");
    const std::array<const Mpeg2Decoded *, 2> references{forward, backward};
    std::array<std::shared_ptr<const Mpeg2Backing>, 2> anchors;
    std::vector<BackingAccess::Reservation> uses;
    uses.reserve(anchors.size());
    for (unsigned i = 0; i < references.size(); ++i) {
        if (!references[i])
            continue;
        anchors[i] = references[i]->backing_;
        if (anchors[i]->owner != channel_.get() || !references[i]->anchor_ || references[i]->poisoned())
            throw std::invalid_argument("MPEG-2 anchor is not usable on this channel");
        if (i == 0 || anchors[i] != anchors[0])
            uses.push_back(anchors[i]->picture.pixels->access_.reserve());
    }

    if (!work_)
        work_ = std::make_unique<Workspace>(device_, channel_);
    auto &work = *work_;
    auto output = std::make_shared<Mpeg2Backing>(device_, channel_);
    {
        const auto config = work.setup.pixels->map_cpu();
        std::copy(setup.begin(), setup.end(), config.data());
        std::fill_n(config.data() + setup.size(), page - setup.size(), std::byte{0});
        const auto coded = work.stream.pixels->map_cpu();
        std::copy(stream.bytes.begin(), stream.bytes.end(), coded.data());
        std::fill_n(coded.data() + stream.bytes.size(), page, std::byte{0});
        const auto offsets = work.slices.pixels->map_cpu();
        std::fill_n(offsets.data(), page, std::byte{0});
        for (std::size_t i = 0; i < stream.offsets.size(); ++i)
            for (unsigned byte = 0; byte < 4; ++byte)
                offsets.data()[4 * i + byte] = static_cast<std::byte>(stream.offsets[i] >> (8 * byte));
    }
    work.histogram.clear();
    work.status.clear();

    Gather gather(47);
    method(gather, 0x400, 0x2051);
    method(gather, 0x40c, picture_index_);
    method(gather, 0x200, 1);
    bind(gather, 0x404, work.setup.range());
    bind(gather, 0x408, work.stream.range());
    bind(gather, 0x410, work.slices.range());
    bind(gather, 0x420, work.histogram.range());
    bind(gather, 0x424, work.status.range());
    const auto bind_picture = [&](unsigned slot, const Mpeg2Backing &source) {
        const auto &map = source.picture.mapping;
        bind(gather, 0x430 + 4 * slot, map.range(0, layout.luma_size()), sector);
        bind(gather, 0x474 + 4 * slot, map.range(plane_bytes, layout.chroma_size()), sector);
    };
    bind_picture(0, *output);
    bind_picture(1, anchors[0] ? *anchors[0] : *output);
    bind_picture(2, anchors[1] ? *anchors[1] : anchors[0] ? *anchors[0] : *output);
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

    pending_ = std::move(output);
    pending_anchors_ = std::move(anchors);
    NvdecStatus report{};
    try {
        if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit NVDEC MPEG-2 picture");
        if (!sync_.wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("NVDEC MPEG-2 completion timed out");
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
    const auto blocks = ((layout.width + 15) / 16) * ((layout.height + 15) / 16);
    if (report.failed() || report.macroblocks != blocks) {
        needs_intra_ = true;
        pending_.reset();
        work_.reset();
        throw std::runtime_error("invalid NVDEC MPEG-2 status: macroblocks=" + std::to_string(report.macroblocks) +
                                 " mb_errors=" + std::to_string(report.macroblock_errors) +
                                 " error=" + std::to_string(report.error) +
                                 " slice_error=" + std::to_string(report.slice_error));
    }
    needs_intra_ = false;
    return {std::move(pending_), layout, !bidirectional};
}

} // namespace tegra
