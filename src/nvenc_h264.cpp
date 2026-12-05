#include "nvenc_h264.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>

namespace tegra {
namespace {

constexpr unsigned width = 320;
constexpr unsigned height = 240;
constexpr unsigned packet_capacity = width * height * 3;
constexpr unsigned macroblocks = (width / 16) * (height / 16);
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

void make_intra_tables(std::byte *data, unsigned me, unsigned md, unsigned quant)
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

    set_le(data, md + 4, 0x1ff | (0xfU << 18) | (0xfU << 22));
    set_le(data, md + 8, 0x7f | (0xfU << 8) | (0xfU << 16) | (0xeU << 24));
    set_le(data, md + 36, 0x00040018);
    set_le(data, md + 48, 0xffff0000);
    set_le(data, md + 52, 0x1ce2ffff);
    set_le(data, md + 56, 0xa4c80000);
    set_le(data, md + 60, 0x21);

    // Quantization run vectors, plane thresholds and transform dead zones.
    set_le(data, quant, 0xaaff056b);
    set_le(data, quant + 4, 0x000fffaa);
    set_le(data, quant + 8, 0x000f0f0f);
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

void make_setup(Buffer &config, unsigned history, unsigned packet,
                const NvencIdrParameters &parameters, unsigned idr_pic_id, unsigned frame)
{
    const auto &headers = parameters.headers;
    const unsigned qp = parameters.qp;
    const auto cpu = config.backing->map_cpu();
    auto *data = cpu.data();
    std::fill_n(data, config.backing->size(), std::byte{0});
    set_le(data, 0, 0xc5b70006); // NVENC 7.0 picture ABI.
    for (const unsigned surface : {0x04, 0x24, 0x44}) {
        set_le(data, surface, (width - 1) | ((height - 1) << 16));
        set_le(data, surface + 4, width | (width << 16));
        set_le(data, surface + 28, 2); // Xavier GOB layout from the reference trace.
    }
    // This firmware writes slice data. Level signalling lives in the SPS.
    set_le(data, 0x64, headers.profile_idc | (1U << 16) | (headers.poc_type << 18) |
                       ((headers.frame_number_bits - 4) << 20) |
                       ((headers.poc_bits - 4) << 24) | (1U << 28));
    set_le(data, 0x68, (unsigned(headers.cabac) << 8) |
                       ((headers.default_l0_references - 1) << 9) |
                       ((static_cast<unsigned>(static_cast<int>(headers.initial_qp) - 26) & 63) << 21));
    set_le(data, 0x6c, unsigned(headers.deblocking) << 6);
    // Constant QP uses the I entry of the public PPS/RC controls.
    set_le(data, 0x70, 2 | ((frame ? qp : 28U) << 8) | (30U << 16) | (qp << 24));
    set_le(data, 0x74, 51U << 24);
    set_le(data, 0x78, 0x03063333);
    set_le(data, 0x7c, 286);
    set_le(data, 0x80, 307);
    set_le(data, 0x84, 256);
    set_le(data, 0x88, 24U << 8);
    set_le(data, 0x8c, 2'560'000);
    set_le(data, 0x90, 2'560'000);
    set_le(data, 0x94, 1'000'000);
    set_le(data, 0xa0, 8);
    set_le(data, 0xa4, 7);
    set_le(data, 0xa8, 0x6aa);
    set_le(data, 0xb0, 0x8a);
    set_le(data, 0xb8, 0x10000);
    set_le(data, 0xbc, 0x10200);

    constexpr unsigned me_table = 0x200;
    constexpr unsigned md_table = 0x300;
    constexpr unsigned slice_table = 0x400;
    constexpr unsigned quant_table = 0x1400;
    std::fill_n(data + 0xc8, 16, std::byte{0xfe});  // Empty reference lists.
    std::fill_n(data + 0xd8, 144, std::byte{0xff}); // Unused temporal distances and scales.
    set_le(data, 0x170, macroblocks);
    if (frame) {
        data[0xc8] = std::byte{0}; // The previous reconstruction occupies L0 slot zero.
        data[0xd8] = std::byte{1}; // Temporal distance in frames.
        for (unsigned row = 0; row < 8; ++row)
            set_u16(data, 0xe8 + 16 * row, 256);
        set_le(data, 0x168, 0xfefefefe);
        set_le(data, 0x16c, 0xfefefefe);
        set_u16(data, 0x17c, frame);
        set_u16(data, 0x17e, headers.poc_type == 0 ? frame * 2 : 0);
    } else {
        set_u16(data, 0x180, idr_pic_id);
    }
    set_le(data, 0x18c, slice_table);
    set_le(data, 0x190, me_table);
    set_le(data, 0x194, md_table);
    set_le(data, 0x198, quant_table);
    set_le(data, 0x19c, history);
    set_le(data, 0x1a0, packet);
    set_le(data, 0x1a8, (frame ? 0U : 3U << 2) | (1U << 4) | (1U << 7));
    set_le(data, 0x1b4, 128); // Slice status follows the picture status.

    make_intra_tables(data, me_table, md_table, quant_table);
    set_le(data, slice_table, macroblocks | (qp << 19));
    set_le(data, slice_table + 8, (1U << 8) | (51U << 16));
    if (frame)
        set_le(data, slice_table + 12, 1); // Override the active L0 count to one.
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

constexpr unsigned plane_allocation = 131072;

std::shared_ptr<EngineChannel> open_encoder(const std::shared_ptr<const DrmDevice> &device)
{
    auto channel = std::make_shared<EngineChannel>(device, 0x21);
    if (channel->channel().version() != 0x19 ||
        !(channel->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT))
        throw std::invalid_argument("NVENC channel does not match the qualified Xavier ABI");
    return channel;
}

}  // namespace

struct NvencH264::Workspace {
    Buffer config, status, packet, history, rate_control, colocated, rec_y, rec_uv;
    std::shared_ptr<GemBuffer> tiled;
    std::unique_ptr<Buffer> second_colocated;
    std::array<std::unique_ptr<Buffer>, 2> me;

    Workspace(const std::shared_ptr<const DrmDevice> &device,
              const std::shared_ptr<const EngineChannel> &channel)
        : config(device, channel, 8192, read), status(device, channel, 4096, write),
          packet(device, channel, 233472, write), history(device, channel, 8192, write),
          rate_control(device, channel, 4096, write), colocated(device, channel, 20480, write),
          rec_y(device, channel, plane_allocation, write),
          rec_uv(device, channel, plane_allocation, write),
          tiled(std::make_shared<GemBuffer>(device, 2 * plane_allocation)) {}
};

NvencH264::NvencH264(std::shared_ptr<const DrmDevice> device)
    : device_(std::move(device)), channel_(open_encoder(device_)), sync_(device_->ioctl()),
      workspace_(std::make_unique<Workspace>(device_, channel_))
{
    if (sync_.id() >= (1U << 10))
        throw std::invalid_argument("NVENC syncpoint is outside the supported gather range");
}

NvencH264::~NvencH264() = default;

BlockLinear420 NvencH264::input_layout()
{
    return {width, height, width, 1, plane_allocation, false};
}

NvencH264Result NvencH264::encode_idr(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                             Nv12Layout source_layout,
                                             const NvencIdrParameters &parameters,
                                             std::shared_ptr<GemBuffer> reconstruction)
{
    return encode(vic, std::move(source), source_layout, parameters, std::move(reconstruction), false);
}

NvencH264Result NvencH264::encode_p(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                          Nv12Layout source_layout,
                                          const NvencIdrParameters &parameters,
                                          std::shared_ptr<GemBuffer> reconstruction)
{
    return encode(vic, std::move(source), source_layout, parameters, std::move(reconstruction), true);
}

NvencH264Result NvencH264::encode(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                        Nv12Layout source_layout,
                                        const NvencIdrParameters &parameters,
                                        std::shared_ptr<GemBuffer> reconstruction, bool predicted)
{
    const auto layout = input_layout();
    const auto &headers = parameters.headers;
    if (!source || source_layout.width != layout.width || source_layout.height != layout.height ||
        headers.width != layout.width || headers.height != layout.height ||
        headers.level != 21 || parameters.qp < 1 || parameters.qp > 51 ||
        (parameters.idr_pic_id && *parameters.idr_pic_id > 65535))
        throw std::invalid_argument("picture is outside the qualified Main IDR configuration");
    auto header_bytes = h264_main_headers(headers);
    std::vector<std::byte> output;
    if (!predicted)
        output = header_bytes;
    // Packet storage must exist before hardware can advance the reference chain.
    output.reserve(output.size() + packet_capacity);
    const bool ip_compatible = (headers.poc_type == 2 || headers.poc_bits == 8) &&
        headers.frame_number_bits == 8 && headers.max_references == 1 &&
        headers.default_l0_references == 1;

    std::lock_guard lock(mutex_);
    if (pending_input_)
        throw std::logic_error("NVENC session has an unresolved submission");
    if (index_ == std::numeric_limits<unsigned>::max())
        throw std::overflow_error("NVENC picture index exhausted");
    if (predicted && (!ip_compatible || !ip_sequence_ || active_headers_ != header_bytes ||
                      !last_reconstruction_ ||
                      !reconstruction || last_reconstruction_ == reconstruction ||
                      last_reconstruction_ == source || gop_frame_ >= 16))
        throw std::invalid_argument("P picture requires a distinct previous reconstruction in a qualified IP sequence");
    const unsigned frame = predicted ? gop_frame_ + 1 : 0;
    const unsigned next_idr = last_idr_ == 0 ? 1 : 0;
    unsigned idr = parameters.idr_pic_id.value_or(next_idr);
    if (!predicted && gop_frame_ == 0 && last_idr_ == idr) {
        if (!parameters.repair_repeated_idr_id)
            throw std::invalid_argument("consecutive H.264 IDRs must have distinct picture IDs");
        idr = next_idr;
    }

    std::optional<BackingAccess::Reservation> reconstruction_use;
    std::unique_ptr<ChannelMapping> reconstructed;
    if (reconstruction) {
        if (reconstruction == source ||
            reconstruction->size() < layout.uv_offset + layout.chroma_size())
            throw std::invalid_argument("invalid H.264 reconstructed surface");
        reconstruction_use.emplace(reconstruction->access_.reserve());
        reconstructed = std::make_unique<ChannelMapping>(channel_, reconstruction, write);
    }
    auto &memory = *workspace_;
    std::optional<BackingAccess::Reservation> reference_use;
    std::unique_ptr<ChannelMapping> reference;
    if (predicted) {
        reference_use.emplace(last_reconstruction_->access_.reserve());
        reference = std::make_unique<ChannelMapping>(channel_, last_reconstruction_, read);
        if (!memory.second_colocated)
            memory.second_colocated = std::make_unique<Buffer>(device_, channel_, 20480, write);
        for (auto &buffer : memory.me)
            if (!buffer)
                buffer = std::make_unique<Buffer>(device_, channel_, 4096, write);
        if (frame == 1)
            memory.me[0]->fill(std::byte{0});
    }
    if (memory.tiled->poisoned())
        throw std::logic_error("NVENC upload backing has an unresolved operation");
    vic.tile_420(std::move(source), source_layout, memory.tiled, layout);
    auto input_use = memory.tiled->access_.reserve();
    auto input = std::make_unique<ChannelMapping>(channel_, memory.tiled, read);
    memory.status.fill(std::byte{0});
    make_setup(memory.config, 7680, packet_capacity, parameters, idr, frame);

    tegra::Gather gather(64);
    constexpr unsigned const_qp_control = 3 | (1U << 8) | (1U << 11) | (1U << 12);
    method(gather, 0x700, const_qp_control);
    method(gather, 0x704, index_);
    method(gather, 0x200, 1);
    address(gather, 0x710, memory.config);
    address(gather, 0x718, memory.status);
    address(gather, 0x71c, memory.packet);
    address(gather, 0x720, memory.history);
    address(gather, 0x724, memory.rate_control);
    address(gather, 0x734, input->range(0, layout.luma_size()), sector);
    const auto chroma = input->range(layout.uv_offset, layout.chroma_size());
    address(gather, 0x740, chroma, sector);
    address(gather, 0x744, chroma, sector);
    if (reference) {
        address(gather, 0x738, *memory.me[(frame - 1) & 1]);
        address(gather, 0x73c, *memory.me[frame & 1]);
        address(gather, 0x400, reference->range(0, layout.luma_size()), sector);
        address(gather, 0x440, reference->range(layout.uv_offset, layout.chroma_size()), sector);
        address(gather, 0x728, frame & 1 ? memory.colocated : *memory.second_colocated);
    }
    address(gather, 0x72c, frame & 1 ? *memory.second_colocated : memory.colocated);
    if (reconstructed) {
        address(gather, 0x730, reconstructed->range(0, layout.luma_size()), sector);
        address(gather, 0x74c, reconstructed->range(layout.uv_offset, layout.chroma_size()), sector);
    } else {
        address(gather, 0x730, memory.rec_y, sector);
        address(gather, 0x74c, memory.rec_uv, sector);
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
    pending_input_ = std::move(input);
    pending_reconstruction_ = std::move(reconstructed);
    pending_reference_ = std::move(reference);
    try {
        if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit H.264 NVENC picture");
        if (!sync_.wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("H.264 NVENC picture timed out");
    } catch (...) {
        input_use.poison();
        if (reconstruction_use)
            reconstruction_use->poison();
        if (reference_use)
            reference_use->poison();
        throw;
    }

    pending_reconstruction_.reset();
    pending_reference_.reset();
    const auto report = memory.status.backing->map_cpu();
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
    if (index != index_ || (code != 0 && code != 2) || type_and_slices != (predicted ? 0x10000U : 0x10003U) ||
        bits % 8 || bits / 8 < 5 || start || end != bits / 8 || end > packet_capacity ||
        intra + inter != macroblocks || (!predicted && inter) || average_qp > 51)
        throw std::runtime_error("invalid NVENC packet status (index " + std::to_string(index) +
                                 ", status " + std::to_string(code) + ", bits " + std::to_string(bits) + ")");

    const auto payload = memory.packet.backing->map_cpu();
    const auto *data = reinterpret_cast<const unsigned char *>(payload.data());
    const unsigned prefix = data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1 ? 4 : 3;
    if ((prefix == 3 && (data[0] != 0 || data[1] != 0 || data[2] != 1)) ||
        end <= prefix + 1 || (data[prefix] & 0x9f) != (predicted ? 1U : 5U) || !(data[prefix] & 0x60))
        throw std::runtime_error("NVENC packet is missing the requested Annex B picture type");
    pending_input_.reset();
    ++index_;
    if (!predicted) {
        last_idr_ = idr;
        ip_sequence_ = ip_compatible;
        active_headers_ = ip_sequence_ ? std::move(header_bytes) : std::vector<std::byte>{};
    }
    gop_frame_ = frame;
    last_reconstruction_ = ip_sequence_ ? std::move(reconstruction) : nullptr;
    output.insert(output.end(), payload.data(), payload.data() + end);
    return {std::move(output), intra, inter, average_qp};
}

}  // namespace tegra
