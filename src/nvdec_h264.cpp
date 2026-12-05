#include "nvdec_h264.hpp"

#include <algorithm>
#include <cerrno>
#include <stdexcept>
#include <system_error>

namespace tegra {
namespace {

// Geometry and firmware scratch sizes verified against the 1280x720 Xavier
// IDR captures. General picture layouts require separate qualification.
constexpr BlockLinear420 output_layout{1280, 720, 1280, 4, 0x100000, false};
constexpr unsigned width_mb = output_layout.width / 16;
constexpr unsigned height_mb = output_layout.height / 16;
constexpr unsigned mbhist_bytes = 8448;
constexpr unsigned history_bytes = 178 * 256;
constexpr unsigned config_size = 1024;
constexpr unsigned status_size = 64;
constexpr unsigned scratch_alignment = 4096;
constexpr unsigned max_stream = 4 * 1024 * 1024;

void store(std::byte *out, unsigned offset, std::uint32_t value)
{
    for (unsigned index = 0; index < 4; ++index)
        out[offset + index] = static_cast<std::byte>(value >> (index * 8));
}

unsigned load(const std::byte *data, unsigned offset)
{
    unsigned value = 0;
    for (unsigned index = 0; index < 4; ++index)
        value |= std::to_integer<unsigned>(data[offset + index]) << (index * 8);
    return value;
}

void validate(const H264SliceStream &stream, const H264Idr &p)
{
    if (stream.bytes.empty() || stream.bytes.size() > max_stream ||
        stream.offsets.size() < 2 || stream.offsets.size() > 256 ||
        stream.offsets.front() != 0 || stream.bytes.size() < h264_stream_end.size() ||
        stream.offsets.back() != stream.bytes.size() - h264_stream_end.size() ||
        !std::equal(h264_stream_end.begin(), h264_stream_end.end(),
                    stream.bytes.end() - h264_stream_end.size()) ||
        !std::is_sorted(stream.offsets.begin(), stream.offsets.end()) ||
        std::adjacent_find(stream.offsets.begin(), stream.offsets.end()) != stream.offsets.end())
        throw std::invalid_argument("invalid NVDEC H.264 slice stream");
    for (std::size_t index = 0; index + 1 < stream.offsets.size(); ++index) {
        const auto pos = stream.offsets[index];
        if (stream.offsets[index + 1] - pos < 5 ||
            stream.bytes[pos] != std::byte{0} || stream.bytes[pos + 1] != std::byte{0} ||
            stream.bytes[pos + 2] != std::byte{1} ||
            (std::to_integer<unsigned>(stream.bytes[pos + 3]) & 0x9f) != 5 ||
            !(std::to_integer<unsigned>(stream.bytes[pos + 3]) & 0x60))
            throw std::invalid_argument("slice is not a reference H.264 IDR");
    }
    if (p.log2_frame_number_minus4 > 12 || p.log2_poc_minus4 > 12 || p.poc_type > 2 ||
        p.poc_type == 1 || p.ref_l0_minus1 > 15 || p.ref_l1_minus1 > 15 ||
        p.initial_qp_minus26 < -26 || p.initial_qp_minus26 > 25 ||
        p.chroma_qp_offset < -12 || p.chroma_qp_offset > 12 ||
        p.second_chroma_qp_offset < -12 || p.second_chroma_qp_offset > 12 ||
        p.weighted_bipred > 2)
        throw std::invalid_argument("unsupported NVDEC H.264 IDR parameters");
}

void pack(std::byte *config, const H264SliceStream &stream, const H264Idr &p)
{
    std::fill_n(config, config_size, std::byte{0});
    store(config, 72, stream.bytes.size());
    store(config, 76, stream.offsets.size() - 1);
    store(config, 80, mbhist_bytes);
    store(config, 88, p.log2_poc_minus4);
    store(config, 96, 1); // frame_mbs_only_flag
    store(config, 100, width_mb);
    store(config, 104, height_mb);
    store(config, 108, 3U << 2); // TBL, NVDEC GOB_16 encoding (VIC block_height=4)
    store(config, 112, p.cabac);
    store(config, 116, p.bottom_field_order_in_frame);
    store(config, 120, p.ref_l0_minus1);
    store(config, 124, p.ref_l1_minus1);
    store(config, 128, p.deblock_control);
    store(config, 132, p.redundant_pic_count);
    store(config, 136, p.transform8x8);
    store(config, 140, output_layout.stride);
    store(config, 144, output_layout.stride);
    store(config, 172, history_bytes / 256);
    store(config, 176,
          (std::uint32_t(p.direct8x8) << 1) | (std::uint32_t(p.weighted_pred) << 2) |
          (std::uint32_t(p.constrained_intra) << 3) | (1U << 4) |
          (p.log2_frame_number_minus4 << 8) | (1U << 12) | (p.poc_type << 14) |
          ((std::uint32_t(p.initial_qp_minus26) & 63) << 16) |
          ((std::uint32_t(p.chroma_qp_offset) & 31) << 22) |
          ((std::uint32_t(p.second_chroma_qp_offset) & 31) << 27));
    store(config, 180, p.weighted_bipred); // current and colocated picture slots are zero
    std::fill_n(config + 448, 224, std::byte{16});
    store(config, 720, 1); // lossless_ipred8x8_filter_enable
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

struct JobBuffer {
    std::shared_ptr<GemBuffer> buffer;
    ChannelMapping mapping;

    JobBuffer(const std::shared_ptr<const EngineChannel> &channel,
              const std::shared_ptr<const DrmDevice> &device, std::size_t size,
              std::uint32_t permissions)
        : buffer(std::make_shared<GemBuffer>(device, size)), mapping(channel, buffer, permissions) {}

    BufferRange whole() const { return mapping.range(0, buffer->size()); }
};

constexpr auto input = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr auto scratch = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;

}  // namespace

struct NvdecH264::Job {
    JobBuffer config, bitstream, slices, status, pixels, colocated, history, mbhist, histogram;

    Job(const std::shared_ptr<const EngineChannel> &channel,
        const std::shared_ptr<const DrmDevice> &device, const H264SliceStream &stream)
        : config(channel, device, scratch_alignment, input),
          bitstream(channel, device, stream.bytes.size() + scratch_alignment, input),
          slices(channel, device, scratch_alignment, input),
          status(channel, device, scratch_alignment, scratch),
          pixels(channel, device, output_layout.uv_offset + output_layout.chroma_size(), scratch),
          colocated(channel, device, 1024 * 1024, scratch),
          history(channel, device, history_bytes, scratch),
          mbhist(channel, device, mbhist_bytes, scratch),
          histogram(channel, device, scratch_alignment, scratch) {}
};

NvdecH264::NvdecH264(std::shared_ptr<const DrmDevice> device)
    : device_(std::move(device)), channel_(std::make_shared<EngineChannel>(device_, 0xf0)),
      syncpoint_(device_->ioctl())
{
    if (channel_->channel().version() != 0x19 ||
        !(channel_->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT) ||
        syncpoint_.id() >= (1U << 10))
        throw std::invalid_argument("NVDEC is not the qualified Tegra194 channel");
}

NvdecH264::~NvdecH264() = default;

NvdecIdrResult NvdecH264::decode_idr(const H264SliceStream &stream, const H264Idr &parameters)
{
    validate(stream, parameters);
    std::lock_guard lock(mutex_);
    if (pending_)
        throw std::logic_error("NVDEC session has an unresolved job");
    auto job = std::make_unique<Job>(channel_, device_, stream);
    {
        auto map = job->config.buffer->map_cpu();
        pack(map.data(), stream, parameters);
    }
    {
        auto map = job->bitstream.buffer->map_cpu();
        std::copy(stream.bytes.begin(), stream.bytes.end(), map.data());
    }
    {
        auto map = job->slices.buffer->map_cpu();
        for (unsigned index = 0; index < stream.offsets.size(); ++index)
            store(map.data(), index * 4, stream.offsets[index]);
    }

    Gather gather(160);
    // The order and method numbers agree with the qualified Baseline IDR
    // gather. The only reference slot used by an IDR is its destination.
    method(gather, 0x400, 0x2053);
    method(gather, 0x40c, 0);
    method(gather, 0x200, 3);
    address(gather, 0x404, job->config.whole());
    address(gather, 0x500, job->mbhist.whole());
    address(gather, 0x408, job->bitstream.whole());
    address(gather, 0x410, job->slices.whole());
    address(gather, 0x424, job->status.whole());
    address(gather, 0x414, job->colocated.whole());
    address(gather, 0x418, job->history.whole());
    address(gather, 0x420, job->histogram.whole());
    const auto y = job->pixels.mapping.range(0, output_layout.luma_size());
    const auto uv = job->pixels.mapping.range(output_layout.uv_offset, output_layout.chroma_size());
    for (unsigned slot = 0; slot < 17; ++slot) {
        address(gather, 0x430 + 4 * slot, y, DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT);
        address(gather, 0x474 + 4 * slot, uv, DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT);
    }
    method(gather, 0x300, 0x100);
    gather.append(0x20000001);
    gather.append((1U << 10) | syncpoint_.id());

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
    submit.syncpt.id = syncpoint_.id();
    submit.syncpt.increments = 1;

    // All storage is private and retained on ambiguity. Publish only the
    // completed, verified output backing after the OP_DONE increment.
    pending_ = std::move(job);
    if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
        throw std::system_error(errno, std::generic_category(), "submit NVDEC H.264 IDR");
    if (!syncpoint_.wait(submit.syncpt.value, std::chrono::seconds(2)))
        throw std::runtime_error("NVDEC H.264 IDR completion timed out");

    auto done = std::move(pending_);
    const auto status = done->status.buffer->map_cpu();
    const auto macroblocks = load(status.data(), 0);
    const auto mb_errors = load(status.data(), 4);
    const auto firmware_error = load(status.data(), 12);
    const auto slice_error = load(status.data(), 52);
    if (macroblocks != width_mb * height_mb || mb_errors || firmware_error || slice_error)
        throw std::runtime_error("NVDEC H.264 IDR status: macroblocks=" + std::to_string(macroblocks) +
                                 " mb_errors=" + std::to_string(mb_errors) +
                                 " firmware_error=" + std::to_string(firmware_error) +
                                 " slice_error=" + std::to_string(slice_error));
    return {done->pixels.buffer, output_layout, macroblocks};
}

}  // namespace tegra
