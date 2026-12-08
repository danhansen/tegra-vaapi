#include "nvjpg_decode.hpp"

#include <algorithm>
#include <cerrno>
#include <stdexcept>
#include <system_error>

namespace tegra {
namespace {

constexpr unsigned page = 4096;
constexpr unsigned plane_alignment = 128 * 1024;
constexpr unsigned read = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr unsigned rw = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr unsigned write = DRM_TEGRA_CHANNEL_MAP_WRITE;

unsigned align(unsigned size, unsigned alignment)
{
    return (size + alignment - 1) & ~(alignment - 1);
}

unsigned sampling(JpegSampling value)
{
    switch (value) {
    case JpegSampling::gray: return 0;
    case JpegSampling::yuv420: return 1;
    case JpegSampling::yuv422h: return 2;
    case JpegSampling::yuv422v: return 3;
    case JpegSampling::yuv444: return 4;
    default: throw std::invalid_argument("unsupported NVJPG decoder sampling");
    }
}

void put(NvjpgDecodeSetup &setup, unsigned offset, unsigned value)
{
    for (unsigned i = 0; i < 4; ++i)
        setup[offset + i] = static_cast<std::byte>(value >> (i * 8));
}

unsigned word(const std::byte *bytes, unsigned offset)
{
    unsigned value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= std::to_integer<unsigned>(bytes[offset + i]) << (i * 8);
    return value;
}

void huffman_bank(NvjpgDecodeSetup &out, unsigned offset, const JpegDecodeHuffman &table)
{
    for (unsigned i = 0; i < table.counts.size(); ++i)
        put(out, offset + 4 * i, table.counts[i]);
    if (table.symbols.size() > 162)
        throw std::invalid_argument("invalid NVJPG Huffman table length");
    std::transform(table.symbols.begin(), table.symbols.end(), out.begin() + offset + 0x90,
                   [](unsigned char value) { return static_cast<std::byte>(value); });
}

struct Buffer {
    std::shared_ptr<GemBuffer> pixels;
    ChannelMapping mapping;

    Buffer(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel,
           std::size_t bytes, unsigned permissions, GemBuffer::Usage usage = GemBuffer::Usage::general)
        : pixels(std::make_shared<GemBuffer>(device, bytes, usage)), mapping(channel, pixels, permissions) {}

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

} // namespace

NvjpgDecodeLayout nvjpg_decode_layout(const JpegDecodeImage &image)
{
    sampling(image.sampling);
    const bool gray = image.sampling == JpegSampling::gray;
    const auto &luma = image.planes[0];
    if (!image.width || !image.height || image.width > 4096 || image.height > 4096 ||
        image.components != (gray ? 1U : 3U) || !luma.horizontal || !luma.vertical)
        throw std::invalid_argument("unsupported NVJPG decode extent or components");
    const auto &chroma = gray ? luma : image.planes[1];
    const auto cw = (image.width * chroma.horizontal + luma.horizontal - 1) / luma.horizontal;
    const auto ch = (image.height * chroma.vertical + luma.vertical - 1) / luma.vertical;
    return {image.width, image.height, align(image.width, 256), align(cw, 256),
            gray ? 0U : cw, gray ? 0U : ch, image.sampling};
}

NvjpgDecodeSetup nvjpg_decode_setup(const JpegDecodeImage &image)
{
    const auto layout = nvjpg_decode_layout(image);
    if (!image.scan_size || image.scan_size > (1U << 26) || image.restart > 65535)
        throw std::invalid_argument("unsupported NVJPG decode scan size or restart interval");
    NvjpgDecodeSetup out{};
    constexpr unsigned table_stride = 0x134;
    for (unsigned i = 0; i < image.components; ++i) {
        if (image.scan_order[i] != i)
            throw std::invalid_argument("unsupported NVJPG scan component order");
        const auto &plane = image.planes[i];
        if (plane.dc >= 4 || plane.ac >= 4 || plane.quantizer >= 4 || !image.tables.dc[plane.dc] ||
            !image.tables.ac[plane.ac] || !image.tables.quant[plane.quantizer])
            throw std::invalid_argument("missing NVJPG decode table");
        huffman_bank(out, plane.dc * table_stride, *image.tables.dc[plane.dc]);
        huffman_bank(out, (plane.ac + 4) * table_stride, *image.tables.ac[plane.ac]);
        const auto &quant = *image.tables.quant[plane.quantizer];
        std::transform(quant.begin(), quant.end(), out.begin() + 0x9c0 + plane.quantizer * 64,
                       [](unsigned char value) { return static_cast<std::byte>(value); });
        put(out, 0x9a0 + 8 * i, plane.horizontal | (plane.vertical << 8) | (plane.quantizer << 16) | (plane.ac << 24));
        put(out, 0x9a4 + 8 * i, plane.dc);
    }
    put(out, 0xac0, image.restart);
    put(out, 0xac4, layout.width);
    put(out, 0xac8, layout.height);
    put(out, 0xacc, align(layout.width, image.planes[0].horizontal * 8) / (image.planes[0].horizontal * 8));
    put(out, 0xad0, align(layout.height, image.planes[0].vertical * 8) / (image.planes[0].vertical * 8));
    put(out, 0xad4, image.components);
    put(out, 0xadc, image.scan_size + 2); // Includes the end-of-image marker.
    put(out, 0xae0, sampling(image.sampling));
    put(out, 0xae4, sampling(image.sampling));
    put(out, 0xaec, layout.y_pitch);
    put(out, 0xaf0, layout.uv_pitch);
    put(out, 0xb18, 3); // Planar linear output.
    return out;
}

NvjpgDecoded NvjpgDecoder::decode(const std::vector<std::byte> &packet, const JpegDecodeImage &image,
                                  std::size_t nv12_uv_offset)
{
    auto setup = nvjpg_decode_setup(image);
    const auto layout = nvjpg_decode_layout(image);
    if (image.scan_offset > packet.size() || image.scan_size > packet.size() - image.scan_offset)
        throw std::invalid_argument("NVJPG scan lies outside the compressed buffer");

    const auto *scan = packet.data() + image.scan_offset;
    auto channel = std::make_shared<EngineChannel>(device_, 0xc0);
    Syncpoint sync(device_->ioctl());
    if (channel->channel().version() != 0x19 ||
        !(channel->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT) || sync.id() >= 1024)
        throw std::invalid_argument("incompatible Xavier NVJPG decode channel");

    Buffer config(device_, channel, page, read), status(device_, channel, page, rw),
        input(device_, channel, align(image.scan_size + 2 + 256, page), read);
    const auto rows = (layout.height + image.planes[0].vertical * 8 - 1) / (image.planes[0].vertical * 8);
    const auto luma_size = align(layout.y_pitch * rows * image.planes[0].vertical * 8, plane_alignment);
    const auto chroma_size = std::max(plane_alignment,
        align(layout.uv_pitch * rows * image.planes[1].vertical * 8, plane_alignment));
    // A private MCU-height 4:2:0 target can use the ordinary VA NV12
    // layout directly. NVJPG writes interleaved U/V in memory mode zero.
    const bool native_nv12 = nv12_uv_offset != 0;
    const unsigned visible_y_bytes = layout.y_pitch * layout.height;
    if (native_nv12) {
        if (image.sampling != JpegSampling::yuv420 || layout.height % 16 || layout.width % 2 ||
            nv12_uv_offset < visible_y_bytes || nv12_uv_offset % 256 || nv12_uv_offset > UINT32_MAX - visible_y_bytes / 2 - plane_alignment)
            throw std::invalid_argument("invalid native NVJPG NV12 target");
        put(setup, 0xaf0, layout.y_pitch);
        put(setup, 0xb18, 0);
    }
    constexpr auto readback = GemBuffer::Usage::cpu_read;
    Buffer y(device_, channel, native_nv12 ? align(nv12_uv_offset + visible_y_bytes / 2, plane_alignment) : luma_size,
             write, readback);
    std::optional<Buffer> u, v;
    if (!native_nv12) {
        u.emplace(device_, channel, chroma_size, write, readback);
        v.emplace(device_, channel, chroma_size, write, readback);
    }
    {
        const auto map = config.pixels->map_cpu();
        std::copy(setup.begin(), setup.end(), map.data());
    }
    {
        const auto map = input.pixels->map_cpu();
        std::copy_n(scan, image.scan_size, map.data());
        map.data()[image.scan_size] = std::byte{0xff};
        map.data()[image.scan_size + 1] = std::byte{0xd9};
    }

    Gather gather(30);
    method(gather, 0x200, 1); // JPEG decode application.
    method(gather, 0x700, 3);
    bind(gather, 0x708, config.range());
    bind(gather, 0x710, input.range());
    bind(gather, 0x70c, status.range());
    bind(gather, 0x714, native_nv12 ? y.mapping.range(0, visible_y_bytes) : y.range());
    bind(gather, 0x718, native_nv12 ? y.mapping.range(nv12_uv_offset, visible_y_bytes / 2) : u->range());
    if (!native_nv12)
        bind(gather, 0x71c, v->range());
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
    if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
        throw std::system_error(errno, std::generic_category(), "submit NVJPG decode");
    if (!sync.wait(submit.syncpt.value, std::chrono::seconds(2)))
        throw std::runtime_error("NVJPG decode timed out");
    auto report = status.pixels->map_cpu(GemBuffer::CpuAccess::read);
    const auto consumed = word(report.data(), 0);
    // NVJPG can stop its byte count before the final stuffing byte.
    const bool terminal_stuffing = image.scan_size >= 2 && consumed == image.scan_size - 1 &&
        scan[image.scan_size - 2] == std::byte{0xff} && scan[image.scan_size - 1] == std::byte{0};
    if ((consumed != image.scan_size && !terminal_stuffing) || word(report.data(), 4) || word(report.data(), 8))
        throw std::runtime_error("invalid NVJPG decode completion record");
    report.finish();
    if (native_nv12) {
        auto nv12_layout = layout;
        nv12_layout.uv_pitch = layout.y_pitch;
        return {nv12_layout, {}, {}, {}, y.pixels};
    }
    if (!layout.chroma_width)
        return {layout, y.pixels, {}, {}};
    return {layout, y.pixels, u->pixels, v->pixels};
}

} // namespace tegra
