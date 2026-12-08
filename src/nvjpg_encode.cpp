#include "nvjpg_encode.hpp"

#include <algorithm>
#include <cerrno>
#include <stdexcept>
#include <system_error>

namespace tegra {
namespace {

constexpr unsigned page = 4096;
constexpr unsigned plane_alignment = 128 * 1024;
constexpr auto read = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr auto rw = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;

unsigned align(unsigned size, unsigned alignment)
{
    return (size + alignment - 1) & ~(alignment - 1);
}

struct Buffer {
    std::shared_ptr<GemBuffer> pixels;
    ChannelMapping mapping;

    Buffer(const std::shared_ptr<const DrmDevice> &dev, const std::shared_ptr<EngineChannel> &channel,
           unsigned bytes, unsigned permissions)
        : pixels(std::make_shared<GemBuffer>(dev, bytes)), mapping(channel, pixels, permissions) {}

    BufferRange range() const { return mapping.range(0, pixels->size()); }
};

void method(Gather &gather, unsigned address, unsigned value)
{
    gather.append(0x10100002);
    gather.append(address / 4);
    gather.append(value);
}

void bind(Gather &gather, unsigned address, BufferRange range)
{
    gather.append(0x10100002);
    gather.append(address / 4);
    gather.address(0, range, 8);
}

unsigned word(const std::byte *data, unsigned offset)
{
    unsigned value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= std::to_integer<unsigned>(data[offset + i]) << (i * 8);
    return value;
}

void copy_plane(const std::byte *source, unsigned source_pitch, unsigned width, unsigned height,
                Buffer &plane, unsigned pitch, unsigned coded_height, unsigned pixel_bytes)
{
    const auto map = plane.pixels->map_cpu();
    for (unsigned row = 0; row < coded_height; ++row) {
        const auto *from = source + std::min(row, height - 1) * source_pitch;
        auto *to = map.data() + row * pitch;
        std::copy_n(from, width, to);
        for (unsigned x = width; x < pitch; x += pixel_bytes)
            std::copy_n(from + width - pixel_bytes, pixel_bytes, to + x);
    }
}

} // namespace

std::vector<std::byte> NvjpgEncoder::encode(std::shared_ptr<GemBuffer> input, Nv12Layout source,
                                           unsigned quality)
{
    auto quant = jpeg_scale_quantizers(jpeg_standard_quantizers(), quality);
    return encode(std::move(input), source, quant, nvjpg_jpeg_header(source.width, source.height, quant));
}

std::vector<std::byte> NvjpgEncoder::encode(std::shared_ptr<GemBuffer> input, Nv12Layout source,
                                           const JpegQuantization &quant, std::vector<std::byte> jpeg, bool private_input)
{
    if (!input || input->size() < source.size())
        throw std::invalid_argument("invalid NVJPG input extent");
    const auto pitch = align(source.width, 256);
    const auto height = align(source.height, 16);
    const auto config_data = nvjpg_encode_setup({source.width, source.height, pitch, pitch, JpegInput::nv12},
                                                 quant);
    const auto capacity = word(config_data.data(), 4);
    auto channel = std::make_shared<EngineChannel>(device_, 0xc0);
    Syncpoint sync(device_->ioctl());
    if (channel->channel().version() != 0x19 ||
        !(channel->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT) || sync.id() >= 1024)
        throw std::invalid_argument("incompatible Xavier NVJPG channel");
    Buffer config(device_, channel, page, read), status(device_, channel, page, rw),
        scan(device_, channel, align(capacity, page), rw);
    std::optional<Buffer> luma, chroma;
    std::optional<ChannelMapping> direct;
    std::optional<BackingAccess::Reservation> input_use;
    {
        const auto mapped = config.pixels->map_cpu();
        std::copy(config_data.begin(), config_data.end(), mapped.data());
    }
    // A complete MCU grid needs no edge extension. Keep the private
    // source reserved until the engine has finished reading both planes.
    if (private_input && source.width % 16 == 0 && source.height == height && source.stride == pitch) {
        input_use.emplace(input->access_.reserve());
        direct.emplace(channel, input, read);
    } else {
        luma.emplace(device_, channel, align(pitch * height, plane_alignment), read);
        chroma.emplace(device_, channel, align(pitch * height / 2, plane_alignment), read);
        const auto pixels = input->map_cpu(GemBuffer::CpuAccess::read);
        copy_plane(pixels.data() + source.luma_offset, source.stride, source.width, source.height, *luma, pitch, height, 1);
        copy_plane(pixels.data() + source.uv_offset(), source.stride, source.width,
                   source.height / 2, *chroma, pitch, height / 2, 2);
    }

    Gather gather(26);
    method(gather, 0x200, 2); // JPEG encode application.
    method(gather, 0x700, 3);
    bind(gather, 0x708, config.range());
    bind(gather, 0x710, scan.range());
    bind(gather, 0x70c, status.range());
    bind(gather, 0x714, direct ? direct->range(source.luma_offset, pitch * height) : luma->range());
    bind(gather, 0x718, direct ? direct->range(source.uv_offset(), pitch * height / 2) : chroma->range());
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
    try {
        if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit NVJPG encode");
        if (!sync.wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("NVJPG encode timed out");
    } catch (...) {
        if (input_use)
            input_use->poison();
        throw;
    }

    auto report = status.pixels->map_cpu(GemBuffer::CpuAccess::read);
    const auto size = word(report.data(), 0);
    if (!size || size > capacity || word(report.data(), 4) || word(report.data(), 8) != height / 16)
        throw std::runtime_error("invalid NVJPG encode completion record");
    report.finish();
    auto bytes = scan.pixels->map_cpu(GemBuffer::CpuAccess::read);
    jpeg.insert(jpeg.end(), bytes.data(), bytes.data() + size);
    bytes.finish();
    jpeg.insert(jpeg.end(), {std::byte{0xff}, std::byte{0xd9}});
    return jpeg;
}

} // namespace tegra
