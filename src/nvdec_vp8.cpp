#include "nvdec_vp8.hpp"
#include "nvdec_vp8_setup.hpp"
#include "nvdec_status.hpp"

#include <algorithm>
#include <cerrno>
#include <stdexcept>
#include <string>
#include <system_error>

namespace tegra {
namespace {
constexpr unsigned page = 4096, plane_alignment = 128 * 1024;
constexpr unsigned read = DRM_TEGRA_CHANNEL_MAP_READ, rw = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr unsigned sector = DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT;

std::size_t align(std::size_t value, unsigned alignment)
{
    return (value + alignment - 1) & ~std::size_t(alignment - 1);
}

BlockLinear420 decode_layout(const Vp8Dimensions &size)
{
    if (size.horizontal_scale || size.vertical_scale ||
        !NvdecVp8::supports_extent(size.width, size.height))
        throw std::invalid_argument("VP8 coded geometry outside the supported range");
    const auto pitch = static_cast<unsigned>(align(size.width, 64));
    // VP8's firmware GOB selector zero represents two GOBs. The VIC
    // representation uses the base-2 exponent, independently of sector order.
    constexpr unsigned block_height = 1;
    return {size.width, size.height, pitch, block_height,
            align(pitch * align(size.height, 16), plane_alignment), false};
}

struct Buffer {
    std::shared_ptr<GemBuffer> pixels;
    ChannelMapping mapping;

    Buffer(const std::shared_ptr<const DrmDevice> &device,
           const std::shared_ptr<EngineChannel> &channel, std::size_t bytes, unsigned flags)
        : pixels(std::make_shared<GemBuffer>(device, bytes)), mapping(channel, pixels, flags) {}

    BufferRange range() const { return mapping.range(0, pixels->size()); }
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
}  // namespace

struct NvdecVp8::Workspace {
    unsigned width, height, history_bytes;
    Buffer setup, status, common;
    std::unique_ptr<Buffer> stream;

    Workspace(const std::shared_ptr<const DrmDevice> &device,
              const std::shared_ptr<EngineChannel> &channel, const BlockLinear420 &layout)
        : width(layout.width), height(layout.height), history_bytes(vp8_history_bytes(layout.width)),
          setup(device, channel, page, rw), status(device, channel, page, rw),
          common(device, channel, align(nvdec_vp8_probability_bytes + history_bytes, page), rw) {}

    void reset_entropy()
    {
        const auto seed = vp8_xavier_probability_seed();
        const auto map = common.pixels->map_cpu();
        std::fill_n(map.data(), common.pixels->size(), std::byte{0});
        std::copy(seed.begin(), seed.end(), map.data());
    }
};

struct Vp8Backing {
    const EngineChannel *const owner;
    Buffer picture;

    Vp8Backing(const std::shared_ptr<const DrmDevice> &device,
               const std::shared_ptr<EngineChannel> &channel, const BlockLinear420 &layout)
        : owner(channel.get()),
          picture(device, channel, layout.uv_offset + align(layout.chroma_size(), plane_alignment), rw) {}
};

bool Vp8Decoded::poisoned() const
{
    return backing_->picture.pixels->poisoned();
}

void Vp8Decoded::blit(Vic42 &vic, Linear420View destination, Pixel420 format,
                      std::optional<VicRect> region, VicTransform transform) const
{
    vic.blit_tiled_420(backing_->picture.pixels, {}, layout, std::move(destination), format, region, transform);
}

void Vp8Decoded::detile(Vic42 &vic, const std::shared_ptr<GemBuffer> &destination, Nv12Layout target,
                        std::optional<VicRect> region) const
{
    blit(vic, {target, destination}, layout.format, region, {});
}

bool NvdecVp8::supports_extent(unsigned width, unsigned height)
{
    return width >= min_width && width <= max_width &&
           height >= min_height && height <= max_height &&
           width % 2 == 0 && height % 2 == 0;
}

NvdecVp8::NvdecVp8(std::shared_ptr<const DrmDevice> device)
    : device_(std::move(device)), channel_(std::make_shared<EngineChannel>(device_, 0xf0)),
      sync_(device_->ioctl())
{
    if (channel_->channel().version() != 0x19 ||
        !(channel_->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT) ||
        sync_.id() >= (1U << 10))
        throw std::invalid_argument("NVDEC channel does not match the Xavier ABI");
}

NvdecVp8::~NvdecVp8() = default;

Vp8Decoded NvdecVp8::decode(const std::vector<std::byte> &packet)
{
    if (packet.size() > max_packet_bytes)
        throw std::invalid_argument("VP8 packet exceeds the qualification stream limit");
    std::lock_guard lock(mutex_);
    if (pending_)
        throw std::logic_error("VP8 decoder has an unresolved submission");

    const auto frame = parse_vp8_frame(packet, dimensions_);
    const auto previous = references_;
    return submit_picture(packet, frame, frame.key ? References{} : previous);
}

Vp8Decoded NvdecVp8::decode_coded(const std::vector<std::byte> &partitions, const Vp8Frame &description,
                                  const std::array<const Vp8Decoded *, 3> &references)
{
    if (partitions.size() > max_packet_bytes || description.control.offset)
        throw std::invalid_argument("VP8 VA submission requires a bounded prefix-free partition payload");
    const auto frame = parse_vp8_partitions(partitions, description.dimensions, description.key,
                                            description.version, description.control.bytes);
    std::lock_guard lock(mutex_);
    if (pending_)
        throw std::logic_error("VP8 decoder has an unresolved submission");
    References inputs{};
    if (!frame.key) {
        if (!work_ || dimensions_.width != frame.dimensions.width || dimensions_.height != frame.dimensions.height)
            throw std::invalid_argument("VA VP8 prediction requires a key picture at this extent");
        for (unsigned slot = 0; slot < references.size(); ++slot) {
            const auto *reference = references[slot];
            if (!reference || reference->backing_->owner != channel_.get() ||
                reference->layout.width != dimensions_.width || reference->layout.height != dimensions_.height ||
                reference->poisoned())
                throw std::invalid_argument("VA VP8 reference is not a usable resident picture in this session");
            inputs[slot] = reference->backing_;
        }
    }
    return submit_picture(partitions, frame, inputs);
}

Vp8Decoded NvdecVp8::submit_picture(const std::vector<std::byte> &packet, const Vp8Frame &frame,
                                      const References &inputs)
{
    const auto layout = decode_layout(frame.dimensions);
    const auto setup = vp8_xavier_picture_setup(frame, packet.size(), layout.stride);
    const auto length = packet.size() - frame.control.offset;

    std::vector<BackingAccess::Reservation> reference_uses;
    if (!frame.key) {
        for (auto ref = inputs.begin(); ref != inputs.end(); ++ref) {
            if (!*ref)
                throw std::invalid_argument("VP8 inter picture lacks a committed reference");
            if (std::find(inputs.begin(), ref, *ref) == ref)
                reference_uses.push_back((*ref)->picture.pixels->access_.reserve());
        }
    }

    std::unique_ptr<Workspace> replacement;
    if (!work_ || work_->width != layout.width || work_->height != layout.height) {
        if (!frame.key)
            throw std::invalid_argument("VP8 stream requires a key picture");
        replacement = std::make_unique<Workspace>(device_, channel_, layout);
    }
    auto &work = replacement ? *replacement : *work_;
    const auto required = align(length + page, page);
    if (!work.stream || work.stream->pixels->size() < required)
        work.stream = std::make_unique<Buffer>(device_, channel_, required, read);
    auto output = std::make_shared<Vp8Backing>(device_, channel_, layout);

    {
        const auto map = work.setup.pixels->map_cpu();
        std::fill_n(map.data(), work.setup.pixels->size(), std::byte{0});
        std::copy(setup.begin(), setup.end(), map.data());
        const auto stream = work.stream->pixels->map_cpu();
        std::copy(packet.begin() + frame.control.offset, packet.end(), stream.data());
        std::fill_n(stream.data() + length, page, std::byte{0});
        const auto status = work.status.pixels->map_cpu();
        std::fill_n(status.data(), work.status.pixels->size(), std::byte{0});
    }

    Gather gather(53);
    method(gather, 0x200, 5); // VP8 application.
    method(gather, 0x400, 0x55); // VP8 with timer and firmware concealment.
    method(gather, 0x40c, picture_index_);
    bind(gather, 0x404, work.setup.range());
    bind(gather, 0x408, work.stream->range());
    bind(gather, 0x424, work.status.range());
    bind(gather, 0x540, work.common.mapping.range(0, nvdec_vp8_probability_bytes));
    bind(gather, 0x418, work.common.mapping.range(nvdec_vp8_probability_bytes, work.history_bytes));
    const auto bind_output = [&](unsigned slot, const Vp8Backing &source) {
        const auto &map = source.picture.mapping;
        bind(gather, 0x430 + 4 * slot, map.range(0, layout.luma_size()), sector);
        bind(gather, 0x474 + 4 * slot, map.range(layout.uv_offset, layout.chroma_size()), sector);
    };
    for (unsigned slot = 0; slot < inputs.size(); ++slot)
        bind_output(slot, frame.key ? *output : *inputs[slot]);
    bind_output(3, *output);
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

    // Change persistent scratch only after all fallible submission preparation.
    if (frame.key)
        work.reset_entropy();
    if (replacement)
        work_ = std::move(replacement);
    pending_ = std::move(output);
    pending_references_ = inputs;

    NvdecStatus report{};
    try {
        if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit NVDEC VP8 picture");
        if (!sync_.wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("NVDEC VP8 completion timed out");
        const auto status = work.status.pixels->map_cpu();
        report = NvdecStatus::read(status.data());
        report.require_writeback();
    } catch (...) {
        for (auto &reference : reference_uses)
            reference.poison();
        throw;
    }

    ++picture_index_;
    pending_references_.fill(nullptr);
    const auto blocks = ((layout.width + 15) / 16) * ((layout.height + 15) / 16);
    if (report.failed() || report.macroblocks != blocks) {
        pending_.reset();
        references_.fill(nullptr);
        dimensions_ = {};
        work_.reset();
        throw std::runtime_error("invalid NVDEC VP8 status: macroblocks=" + std::to_string(report.macroblocks) +
                                 " mb_errors=" + std::to_string(report.macroblock_errors) +
                                 " error=" + std::to_string(report.error) +
                                 " slice_error=" + std::to_string(report.slice_error));
    }

    const auto next = next_vp8_references(frame);
    auto completed = std::move(pending_);
    const std::array<std::shared_ptr<const Vp8Backing>, 4> candidates{
        inputs[0], inputs[1], inputs[2], completed};
    for (unsigned slot = 0; slot < references_.size(); ++slot)
        references_[slot] = candidates[static_cast<unsigned>(next[slot])];
    dimensions_ = frame.dimensions;
    return {std::move(completed), layout, frame.visible};
}

}  // namespace tegra
