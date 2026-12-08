#include "vic.hpp"

#include <algorithm>
#include <exception>
#include <cerrno>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <system_error>

namespace tegra {
namespace {

// Firmware layout and commands from the public libdrm VIC4.2 descriptions.
// Store fields explicitly as little endian bytes, independent of host ABI.
constexpr unsigned vic_class = 0x5d;
constexpr unsigned vic42_version = 0x19;
constexpr unsigned argb8888 = 32;
constexpr unsigned nv12 = 67;
constexpr unsigned nv21 = 68;
constexpr unsigned p010 = 82;
constexpr unsigned p012 = 99; // Confirmed by the fenced Xavier vendor P012 copies.
constexpr unsigned vertical_centered_chroma = 1U << 9;
constexpr unsigned centered_chroma = (1U << 7) | vertical_centered_chroma;
constexpr unsigned block_linear = 1U << 11;
constexpr unsigned application_id = 0x200;
constexpr unsigned execute = 0x300;
constexpr unsigned control = 0x704;
constexpr unsigned config_offset = 0x708;
constexpr unsigned filter_offset = 0x70c;
constexpr unsigned output_luma = 0x720;
constexpr unsigned output_chroma = 0x724;
constexpr unsigned input_luma = 0x1200;
constexpr unsigned input_chroma = 0x1204;
constexpr unsigned method_write = 0x10100002;
constexpr unsigned syncpoint_write = 0x20000001;
constexpr unsigned increment_on_engine_done = 1U << 10;
constexpr unsigned unused_chroma_dimension = 0x3fff;
constexpr unsigned extent_limit = 16384;

void write_le(Vic42Config &config, unsigned offset, std::uint64_t value)
{
    for (unsigned byte = 0; byte < sizeof(value); ++byte)
        config[offset + byte] = static_cast<std::byte>(value >> (8 * byte));
}

unsigned to_ten_bits(unsigned component)
{
    return (component * 1023 + 127) / 255;
}

void write_method(Gather &gather, unsigned method, unsigned value)
{
    gather.append(method_write);
    gather.append(method / 4);
    gather.append(value);
}

void write_address(Gather &gather, unsigned method, BufferRange range, unsigned flags = 0)
{
    gather.append(method_write);
    gather.append(method / 4);
    gather.address(0, range, 8, flags);
}

unsigned vic_format(Pixel420 pixels)
{
    switch (pixels) {
    case Pixel420::nv12: return nv12;
    case Pixel420::p010: return p010;
    case Pixel420::p012: return p012;
    }
    throw std::invalid_argument("invalid VIC pixel format");
}

std::uint64_t surface_geometry(unsigned format, unsigned width, unsigned height)
{
    return format | (std::uint64_t(width - 1) << 32) | (std::uint64_t(height - 1) << 46);
}

std::uint64_t plane_geometry(unsigned luma_stride, unsigned height, unsigned chroma_width,
                             unsigned chroma_height)
{
    return std::uint64_t(luma_stride - 1) | (std::uint64_t(height - 1) << 14) |
           (std::uint64_t(chroma_width - 1) << 32) |
           (std::uint64_t(chroma_height - 1) << 46);
}

std::uint64_t output_planes(unsigned luma_pitch, unsigned luma_rows, unsigned chroma_pitch,
                            VicTransform transform)
{
    auto chroma_rows = luma_rows / 2;
    if (transform.transpose) {
        std::swap(luma_pitch, luma_rows);
        std::swap(chroma_pitch, chroma_rows);
    }
    return plane_geometry(luma_pitch, luma_rows, chroma_pitch, chroma_rows);
}

std::uint64_t rectangle(VicRect rect)
{
    return std::uint64_t(rect.left) | (std::uint64_t(rect.right) << 16) |
           (std::uint64_t(rect.top) << 32) | (std::uint64_t(rect.bottom) << 48);
}

std::shared_ptr<EngineChannel> open_vic42(std::shared_ptr<const DrmDevice> device)
{
    auto engine = std::make_shared<EngineChannel>(std::move(device), vic_class);
    if (engine->channel().version() != vic42_version)
        throw std::invalid_argument("Tegra channel does not use the VIC4.2 ABI");
    if (!(engine->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT))
        throw std::invalid_argument("VIC requires coherent GEM storage");
    return engine;
}

}  // namespace

std::size_t ArgbLayout::size() const
{
    if (!width || !height || width > stride || height > extent_limit ||
        stride > extent_limit || stride % 256 != 0)
        throw std::invalid_argument("invalid pitch-linear VIC ARGB layout");
    return std::size_t(stride) * height * 4;
}

Vic42Config vic42_fill_config(ArgbLayout layout, VicRect rect, std::uint32_t argb)
{
    layout.size();
    if (rect.left > rect.right || rect.top > rect.bottom ||
        rect.right >= layout.width || rect.bottom >= layout.height)
        throw std::invalid_argument("invalid VIC fill rectangle");
    Vic42Config config{};
    const std::uint64_t alpha = argb >> 24;
    const std::uint64_t red = to_ten_bits((argb >> 16) & 0xff);
    const std::uint64_t green = to_ten_bits((argb >> 8) & 0xff);
    const std::uint64_t blue = to_ten_bits(argb & 0xff);
    write_le(config, 0x10, (alpha << 8) | (red << 16) | (green << 26) | (blue << 36));
    write_le(config, 0x18, rectangle(rect));
    write_le(config, 0x20, surface_geometry(argb8888, layout.width, layout.height));
    write_le(config, 0x28, plane_geometry(layout.stride, layout.height,
             unused_chroma_dimension + 1, unused_chroma_dimension + 1));
    return config;
}

std::size_t Nv12Layout::size() const
{
    if (!width || !height || width > stride || height > extent_limit ||
        stride > extent_limit || stride % 256 != 0 || width % 2 || height % 2 ||
        plane_rows() < height || plane_rows() > extent_limit || plane_rows() % 2)
        throw std::invalid_argument("invalid pitch-linear VIC NV12 layout");
    if ((luma_offset | chroma_offset) % 256 || luma_offset > UINT32_MAX || chroma_offset > UINT32_MAX ||
        (chroma_offset && chroma_offset < luma_offset + luma_size()) ||
        uv_offset() + luma_size() / 2 > UINT32_MAX)
        throw std::invalid_argument("invalid pitch-linear VIC plane offsets");
    return uv_offset() + luma_size() / 2;
}

std::size_t P010Layout::size() const
{
    if (!width || width > stride / 2)
        throw std::invalid_argument("invalid pitch-linear VIC P010 stride");
    return storage().size();
}

static Vic42Config copy_config(VicRect crop, unsigned width, unsigned height, VicTransform transform = {})
{
    Vic42Config config{};
    const auto bounds = rectangle({0, 0, width - 1, height - 1});
    write_le(config, 0x10, (255ULL << 8) | (std::uint64_t(transform.flip_x) << 48) |
                           (std::uint64_t(transform.flip_y) << 49) | (std::uint64_t(transform.transpose) << 50));
    write_le(config, 0x18, bounds);
    // Slot zero: enable the current frame, opaque constant alpha, and a
    // full-range clamp. Source rectangle coordinates use unsigned 14.16.
    write_le(config, 0x90, (1U << 8) | 1);
    write_le(config, 0xa0, (1023ULL << 10) | (255ULL << 34) | (1ULL << 42));
    write_le(config, 0xb0, (std::uint64_t(crop.left) << 16) | (std::uint64_t(crop.right) << 48));
    write_le(config, 0xb8, (std::uint64_t(crop.top) << 16) | (std::uint64_t(crop.bottom) << 48));
    write_le(config, 0xc0, bounds);
    return config;
}

static void write_color_matrix(Vic42Config &config, VicColor color, double input_full_span = 4 * 255,
                               unsigned cb_lane = 2)
{
    const auto weights = [](VicMatrix matrix) {
        return matrix == VicMatrix::bt709 ? std::pair{0.2126, 0.0722} : std::pair{0.299, 0.114};
    };
    const auto [kr, kb] = weights(color.input_matrix);
    const auto [out_kr, out_kb] = weights(color.output_matrix);
    // VIC applies the matrix to 10-bit code values.
    constexpr double full_span = 4 * 255;
    const auto convert = [&](double y, double u, double v) {
        const auto luma = (y - (color.input_limited ? 64 : 0)) / (color.input_limited ? 876 : input_full_span);
        const auto cb = (u - 512) / (color.input_limited ? 896 : input_full_span);
        const auto cr = (v - 512) / (color.input_limited ? 896 : input_full_span);
        const auto red = luma + 2 * (1 - kr) * cr;
        const auto blue = luma + 2 * (1 - kb) * cb;
        const auto green = (luma - kr * red - kb * blue) / (1 - kr - kb);
        const auto out_y = out_kr * red + (1 - out_kr - out_kb) * green + out_kb * blue;
        const auto chroma = color.output_limited ? 896 : full_span;
        return std::array{out_y * (color.output_limited ? 876 : full_span) + (color.output_limited ? 64 : 0),
                          (blue - out_y) / (2 * (1 - out_kb)) * chroma + 512,
                          (red - out_y) / (2 * (1 - out_kr)) * chroma + 512};
    };
    const auto offset = convert(0, 0, 0);
    const std::array columns{convert(1, 0, 0), convert(0, 1, 0), convert(0, 0, 1)};
    const auto encode = [](double value) { return std::uint64_t(std::llround(value)) & 0xfffff; };
    // Add half an 8-bit code value before VIC truncates its 10-bit result.
    const std::array<unsigned, 3> lanes{0, cb_lane, 3 - cb_lane};
    for (unsigned column = 0; column < 4; ++column) {
        std::uint64_t word = column == 0 ? 8ULL << 60 : column == 1 ? 1ULL << 63 : 0;
        for (unsigned row = 0; row < 3; ++row) {
            const auto component = lanes[row];
            const auto value = column == 3 ? (offset[component] + 2) * 256
                : (columns[lanes[column]][component] - offset[component]) * 65536;
            word |= encode(value) << (20 * row);
        }
        write_le(config, 0xf0 + column * 8, word);
    }
}

static Vic42Config linear_420_config(Nv12Layout source, Nv12Layout destination,
                                     Pixel420 source_format, Pixel420 destination_format,
                                     std::optional<VicRect> source_region = std::nullopt,
                                     std::optional<VicRect> destination_region = std::nullopt,
                                     VicTransform transform = {})
{
    const auto crop = source_region.value_or(VicRect{0, 0, source.width - 1, source.height - 1});
    if (crop.left > crop.right || crop.top > crop.bottom ||
        crop.right >= source.width || crop.bottom >= source.height ||
        (crop.left | crop.top | (crop.right + 1) | (crop.bottom + 1)) % 2)
        throw std::invalid_argument("invalid VIC 4:2:0 source rectangle");
    const auto format = [transform](Pixel420 pixels) {
        return vic_format(pixels) | (pixels == Pixel420::nv12 || transform ? centered_chroma : 0);
    };
    // Firmware plane widths count samples, while relocations cover bytes.
    if (source_format != Pixel420::nv12)
        source.stride /= 2;
    if (destination_format != Pixel420::nv12)
        destination.stride /= 2;
    const auto width = transform.transpose ? destination.height : destination.width;
    const auto height = transform.transpose ? destination.width : destination.height;
    auto config = copy_config(crop, width, height, transform);
    const auto inset = transform.padding ? std::optional{transform.padding->inset} : destination_region;
    if (inset) {
        const auto &rect = *inset;
        if (rect.left > rect.right || rect.top > rect.bottom ||
            rect.right >= destination.width || rect.bottom >= destination.height ||
            (rect.left | rect.top | (rect.right + 1) | (rect.bottom + 1)) % 2)
            throw std::invalid_argument("invalid VIC 4:2:0 destination rectangle");
        const auto bounds = rectangle(rect);
        if (transform.padding) {
            if (destination_region || transform || transform.color ||
                source_format != Pixel420::nv12 || destination_format != Pixel420::nv12)
                throw std::invalid_argument("unsupported VIC padding configuration");
            // Use the full output rectangle so VIC fills the area outside the source slot.
            const auto black = transform.padding->limited ? 64ULL : 0ULL;
            write_le(config, 0x10, (255ULL << 8) | (black << 16) | (512ULL << 26) | (512ULL << 36));
        } else {
            write_le(config, 0x18, bounds);
        }
        write_le(config, 0xc0, bounds);
    }
    // The high-depth selectors order the chroma lanes oppositely to
    // the 8-bit NV12 selector. Keep UV order and the source chroma siting.
    const auto output_format = source_format != Pixel420::nv12 && destination_format == Pixel420::nv12
        ? nv21 | (transform ? centered_chroma : 0) : format(destination_format);
    write_le(config, 0x20, surface_geometry(output_format, width, height));
    write_le(config, 0x28, output_planes(destination.stride, destination.plane_rows(),
                                         destination.stride / 2, transform));
    write_le(config, 0xd0, surface_geometry(format(source_format) | (2U << 19), source.width, source.height));
    write_le(config, 0xd8, plane_geometry(source.stride, source.plane_rows(),
             source.stride / 2, source.plane_rows() / 2));
    if (transform.color) {
        const bool high_depth = source_format != Pixel420::nv12;
        write_color_matrix(config, *transform.color, high_depth ? 1023 : 4 * 255,
                           /*cb_lane=*/high_depth ? 1 : 2);
    }
    return config;
}

Vic42Config vic42_nv12_config(Nv12Layout source, Nv12Layout destination)
{
    source.size();
    destination.size();
    return linear_420_config(source, destination, Pixel420::nv12, Pixel420::nv12);
}

std::size_t BlockLinear420::luma_size() const
{
    const unsigned bytes_per_sample = format == Pixel420::nv12 ? 1 : 2;
    if (!width || !height || width > stride / bytes_per_sample || height > extent_limit ||
        stride > extent_limit || width % 2 || height % 2 || stride % 64 || block_height > 5)
        throw std::invalid_argument("invalid block-linear VIC source");
    const unsigned rows = 8U << block_height;
    return std::size_t(stride) * ((height + rows - 1) & ~(rows - 1));
}

std::size_t BlockLinear420::chroma_size(bool separate) const
{
    const auto luma = luma_size();
    if ((separate && uv_offset) || (!separate && uv_offset < luma) ||
        uv_offset % 256 || uv_offset > (1ULL << 32))
        throw std::invalid_argument("invalid block-linear VIC chroma offset");
    const auto pitch = uv_stride();
    const unsigned bytes_per_sample = format == Pixel420::nv12 ? 1 : 2;
    if (pitch > extent_limit || pitch % 64 || width > pitch / bytes_per_sample)
        throw std::invalid_argument("invalid block-linear VIC chroma stride");
    const unsigned rows = 8U << block_height;
    return std::size_t(pitch) * ((height / 2 + rows - 1) & ~(rows - 1));
}

unsigned sample_bytes(Pixel444 format)
{
    switch (format) {
    case Pixel444::nv24: return 1;
    case Pixel444::p410:
    case Pixel444::p412: return 2;
    }
    throw std::invalid_argument("invalid VIC 4:4:4 pixel format");
}

static std::size_t plane_444_size(unsigned width, unsigned height, unsigned stride,
                                  unsigned pixel_bytes, unsigned pitch_alignment)
{
    if (!width || !height || width > stride / pixel_bytes || height > extent_limit ||
        stride / pixel_bytes > extent_limit || stride % pitch_alignment)
        throw std::invalid_argument("invalid VIC 4:4:4 plane layout");
    return std::size_t(stride) * height;
}

std::size_t Linear444::luma_size() const
{
    if (storage_height && storage_height < height)
        throw std::invalid_argument("4:4:4 storage is shorter than its visible extent");
    return plane_444_size(width, storage_height ? storage_height : height, stride, sample_bytes(format), 256);
}

std::size_t Linear444::chroma_size() const
{
    if (storage_height && storage_height < height)
        throw std::invalid_argument("4:4:4 storage is shorter than its visible extent");
    return plane_444_size(width, storage_height ? storage_height : height, chroma_stride, 2 * sample_bytes(format), 256);
}

std::size_t BlockLinear444::luma_size() const
{
    if (block_height > 5 || height > extent_limit)
        throw std::invalid_argument("invalid VIC 4:4:4 block height");
    const auto rows = 8U << block_height;
    return plane_444_size(width, (height + rows - 1) & ~(rows - 1),
                          stride, sample_bytes(format), 64);
}

std::size_t BlockLinear444::chroma_size(bool separate) const
{
    const auto luma = luma_size();
    if ((separate && uv_offset) || (!separate && uv_offset < luma) ||
        uv_offset % 256 || uv_offset > (1ULL << 32))
        throw std::invalid_argument("invalid VIC 4:4:4 chroma offset");
    const auto rows = 8U << block_height;
    return plane_444_size(width, (height + rows - 1) & ~(rows - 1),
                          chroma_stride, 2 * sample_bytes(format), 64);
}

Vic42::Vic42(std::shared_ptr<const DrmDevice> device)
    : engine_(open_vic42(device)), syncpoint_(device->ioctl()),
      config_(std::make_shared<GemBuffer>(device, 16384)),
      filters_(std::make_shared<GemBuffer>(device, 16384)),
      config_map_(engine_, config_, DRM_TEGRA_CHANNEL_MAP_READ),
      filter_map_(engine_, filters_, DRM_TEGRA_CHANNEL_MAP_READ)
{
    auto map = filters_->map_cpu();
    std::fill_n(map.data(), filters_->size(), std::byte{0});
    map.finish();
    if (syncpoint_.id() >= increment_on_engine_done)
        throw std::invalid_argument("syncpoint ID does not fit the VIC4.2 completion opcode");
}

void Vic42::fill(std::shared_ptr<GemBuffer> destination, ArgbLayout layout, VicRect rect,
                 std::uint32_t argb, std::uint32_t output_syncobj)
{
    submit(vic42_fill_config(layout, rect, argb), {std::move(destination), layout.size()}, {}, output_syncobj);
}

Vic42::Planes Vic42::linear_planes(std::shared_ptr<GemBuffer> buffer, Nv12Layout layout)
{
    return {std::move(buffer), layout.luma_size(), layout.luma_size() / 2, layout.uv_offset(), 0, {},
            layout.luma_offset};
}

void Vic42::blit_nv12(std::shared_ptr<GemBuffer> source, Nv12Layout source_layout,
                       std::shared_ptr<GemBuffer> destination, Nv12Layout destination_layout,
                       std::optional<VicRect> source_region, std::optional<VicRect> destination_region)
{
    source_layout.size();
    destination_layout.size();
    const auto config = linear_420_config(source_layout, destination_layout, Pixel420::nv12, Pixel420::nv12,
                                          source_region, destination_region);
    submit(config, linear_planes(std::move(destination), destination_layout),
           linear_planes(std::move(source), source_layout));
}

void Vic42::blit_p010(std::shared_ptr<GemBuffer> source, P010Layout source_layout,
                     std::shared_ptr<GemBuffer> destination, P010Layout destination_layout,
                     std::optional<VicRect> source_region, std::optional<VicRect> destination_region)
{
    source_layout.size();
    destination_layout.size();
    const auto config = linear_420_config(source_layout.storage(), destination_layout.storage(), Pixel420::p010, Pixel420::p010,
                                          source_region, destination_region);
    submit(config, linear_planes(std::move(destination), destination_layout.storage()),
           linear_planes(std::move(source), source_layout.storage()));
}

Vic42::Planes Vic42::linear_planes(const Linear420View &view, Pixel420 format)
{
    const unsigned sample = format == Pixel420::nv12 ? 1 : 2;
    auto layout = view.layout;
    if (layout.width > layout.stride / sample)
        throw std::invalid_argument("invalid linear VIC luma pitch");
    if (!view.chroma) {
        layout.size();
        return linear_planes(view.luma, layout);
    }
    const auto offset = layout.chroma_offset;
    layout.chroma_offset = 0;
    layout.size();
    if (layout.width > view.chroma_pitch / sample || view.chroma_pitch % 256 ||
        view.chroma_pitch > extent_limit || offset % 256)
        throw std::invalid_argument("invalid separate linear VIC chroma layout");
    return {view.luma, layout.luma_size(), std::size_t(view.chroma_pitch) * (layout.plane_rows() / 2),
            offset, 0, view.chroma, layout.luma_offset};
}

void Vic42::blit_linear_420(Linear420View source, Linear420View destination,
                            Pixel420 source_format, Pixel420 destination_format,
                            std::optional<VicRect> source_region, VicTransform transform)
{
    const auto src = linear_planes(source, source_format);
    const auto dst = linear_planes(destination, destination_format);
    auto config = linear_420_config(source.layout, destination.layout, source_format, destination_format,
                                    source_region, std::nullopt, transform);
    if (source.chroma) {
        const unsigned sample = source_format == Pixel420::nv12 ? 1 : 2;
        write_le(config, 0xd8, plane_geometry(source.layout.stride / sample, source.layout.plane_rows(),
                 source.chroma_pitch / (2 * sample), source.layout.plane_rows() / 2));
    }
    if (destination.chroma) {
        const unsigned sample = destination_format == Pixel420::nv12 ? 1 : 2;
        write_le(config, 0x28, output_planes(destination.layout.stride / sample, destination.layout.plane_rows(),
                                             destination.chroma_pitch / (2 * sample), transform));
    }
    submit(config, dst, src);
}

void Vic42::tile_420(std::shared_ptr<GemBuffer> source, Nv12Layout source_layout,
                    std::shared_ptr<GemBuffer> destination, BlockLinear420 destination_layout,
                    std::optional<VicRect> source_region)
{
    source_layout.size();
    if (destination_layout.format != Pixel420::nv12)
        throw std::invalid_argument("NV12 upload requires an 8-bit tiled destination");
    tile(std::move(source), source_layout, std::move(destination), destination_layout, source_region);
}

void Vic42::tile_p010(std::shared_ptr<GemBuffer> source, P010Layout source_layout,
                     std::shared_ptr<GemBuffer> destination, BlockLinear420 destination_layout,
                     std::optional<VicRect> source_region)
{
    source_layout.size();
    if (destination_layout.format != Pixel420::p010 || destination_layout.vu_order)
        throw std::invalid_argument("P010 upload requires a tiled P010 destination");
    tile(std::move(source), source_layout.storage(),
         std::move(destination), destination_layout, source_region);
}

void Vic42::tile_p012(std::shared_ptr<GemBuffer> source, P012Layout source_layout,
                      std::shared_ptr<GemBuffer> destination, BlockLinear420 destination_layout)
{
    source_layout.size();
    if (destination_layout.format != Pixel420::p012 || destination_layout.vu_order)
        throw std::invalid_argument("P012 upload requires a tiled P012 destination");
    tile(std::move(source), source_layout.storage(), std::move(destination), destination_layout, std::nullopt);
}

void Vic42::tile(std::shared_ptr<GemBuffer> source, Nv12Layout source_layout,
                 std::shared_ptr<GemBuffer> destination, BlockLinear420 destination_layout,
                 std::optional<VicRect> source_region)
{
    if (destination_layout.uv_stride() != destination_layout.stride)
        throw std::invalid_argument("VIC upload requires a shared tiled pitch");
    const auto luma = destination_layout.luma_size();
    const auto chroma = destination_layout.chroma_size();
    const Nv12Layout tiled{destination_layout.width, destination_layout.height, destination_layout.stride};
    auto config = linear_420_config(source_layout, tiled, destination_layout.format, destination_layout.format, source_region);
    const auto format = destination_layout.format == Pixel420::nv12
        ? (destination_layout.vu_order ? nv21 : nv12) | centered_chroma
        : vic_format(destination_layout.format);
    write_le(config, 0x20, surface_geometry(format | block_linear |
             (destination_layout.block_height << 15), tiled.width, tiled.height));
    submit(config, {std::move(destination), luma, chroma, destination_layout.uv_offset,
                    DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT},
           linear_planes(std::move(source), source_layout));
}

void Vic42::blit_tiled_nv12(std::shared_ptr<GemBuffer> source, BlockLinear420 source_layout,
                         std::shared_ptr<GemBuffer> destination, BlockLinear420 destination_layout,
                         VicRect source_region)
{
    if (source_layout.format != Pixel420::nv12 || destination_layout.format != Pixel420::nv12 ||
        source_layout.vu_order || destination_layout.vu_order ||
        destination_layout.uv_stride() != destination_layout.stride)
        throw std::invalid_argument("VIC tiled blit requires tiled NV12 and a shared output pitch");

    const auto input_luma = source_layout.luma_size();
    const auto input_chroma = source_layout.chroma_size();
    const auto output_luma = destination_layout.luma_size();
    const auto output_chroma = destination_layout.chroma_size();
    auto config = linear_420_config({source_layout.width, source_layout.height, source_layout.stride},
        {destination_layout.width, destination_layout.height, destination_layout.stride},
        Pixel420::nv12, Pixel420::nv12, source_region);
    write_le(config, 0x20, surface_geometry(nv12 | centered_chroma | block_linear |
             (destination_layout.block_height << 15), destination_layout.width, destination_layout.height));
    write_le(config, 0xd0, surface_geometry(nv12 | centered_chroma | block_linear |
             (source_layout.block_height << 15) | (1U << 19), source_layout.width, source_layout.height));
    write_le(config, 0xd8, plane_geometry(source_layout.stride, source_layout.height,
             source_layout.uv_stride() / 2, source_layout.height / 2));
    submit(config, {std::move(destination), output_luma, output_chroma, destination_layout.uv_offset,
                    DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT},
           {std::move(source), input_luma, input_chroma, source_layout.uv_offset,
                    DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT});
}

void Vic42::detile_420(std::shared_ptr<GemBuffer> source, BlockLinear420 source_layout,
                       std::shared_ptr<GemBuffer> destination, Nv12Layout destination_layout,
                       std::optional<VicRect> source_region, const VicInputDependency *dependency)
{
    if (source_layout.format != Pixel420::nv12)
        throw std::invalid_argument("NV12 readback requires an 8-bit tiled source");
    blit_tiled_420(std::move(source), {}, source_layout, {destination_layout, std::move(destination)},
           Pixel420::nv12, source_region, {}, dependency);
}

void Vic42::detile_p010(std::shared_ptr<GemBuffer> source, BlockLinear420 source_layout,
                        std::shared_ptr<GemBuffer> destination, P010Layout destination_layout,
                        std::optional<VicRect> source_region)
{
    if (source_layout.format != Pixel420::p010)
        throw std::invalid_argument("P010 readback requires a tiled P010 source");
    blit_tiled_420(std::move(source), {}, source_layout, {destination_layout.storage(), std::move(destination)},
           source_layout.format, source_region);
}

void Vic42::detile_p012(std::shared_ptr<GemBuffer> source, BlockLinear420 source_layout,
                        std::shared_ptr<GemBuffer> destination, P012Layout destination_layout,
                        std::optional<VicRect> source_region)
{
    if (source_layout.format != Pixel420::p012)
        throw std::invalid_argument("P012 readback requires a tiled P012 source");
    blit_tiled_420(std::move(source), {}, source_layout, {destination_layout.storage(), std::move(destination)},
           source_layout.format, source_region);
}

void Vic42::detile_planes_420(std::shared_ptr<GemBuffer> luma, std::shared_ptr<GemBuffer> chroma,
                             BlockLinear420 source_layout, std::shared_ptr<GemBuffer> destination,
                             Nv12Layout destination_layout, std::optional<VicRect> source_region)
{
    if (!chroma)
        throw std::invalid_argument("VIC detile requires both planes");
    blit_tiled_420(std::move(luma), std::move(chroma), source_layout, {destination_layout, std::move(destination)},
           source_layout.format, source_region);
}

void Vic42::blit_tiled_420(std::shared_ptr<GemBuffer> source, std::shared_ptr<GemBuffer> separate_chroma,
                           BlockLinear420 source_layout, Linear420View destination, Pixel420 destination_format,
                           std::optional<VicRect> source_region, VicTransform transform,
                           const VicInputDependency *dependency)
{
    const bool high_depth = source_layout.format != Pixel420::nv12;
    if (high_depth && source_layout.vu_order)
        throw std::invalid_argument("invalid high-depth 4:2:0 readback layout");
    const auto target = linear_planes(destination, destination_format);
    const auto luma = source_layout.luma_size();
    const auto chroma = source_layout.chroma_size(bool(separate_chroma));
    const auto &destination_layout = destination.layout;
    auto config = linear_420_config(
        {source_layout.width, source_layout.height, source_layout.stride}, destination_layout,
        source_layout.format, destination_format, source_region, std::nullopt, transform);
    if (destination.chroma) {
        const unsigned sample = destination_format == Pixel420::nv12 ? 1 : 2;
        write_le(config, 0x28, output_planes(destination_layout.stride / sample, destination_layout.plane_rows(),
                                             destination.chroma_pitch / (2 * sample), transform));
    }
    const unsigned format = source_layout.vu_order ? nv21 : vic_format(source_layout.format);
    const unsigned cache = (high_depth ? 2U : 1U) << 19;
    const unsigned output_format = high_depth && destination_format == Pixel420::nv12
        ? nv21 : vic_format(destination_format);
    const auto width = transform.transpose ? destination_layout.height : destination_layout.width;
    const auto height = transform.transpose ? destination_layout.width : destination_layout.height;
    // Use the linear NV12 chroma grid for tiled input as well.
    // Transformed high-depth input also needs centered chroma.
    const auto chroma_siting = !high_depth || transform ? centered_chroma : 0;
    write_le(config, 0x20, surface_geometry(output_format | chroma_siting, width, height));
    write_le(config, 0xd0, surface_geometry(format | chroma_siting | block_linear |
             (source_layout.block_height << 15) | cache, source_layout.width, source_layout.height));
    const unsigned sample_bytes = high_depth ? 2 : 1;
    write_le(config, 0xd8, plane_geometry(source_layout.stride / sample_bytes, source_layout.height,
             source_layout.uv_stride() / (2 * sample_bytes), source_layout.height / 2));

    submit(config, target, {std::move(source), luma, chroma, source_layout.uv_offset,
            DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT, std::move(separate_chroma)}, 0, dependency);
}

static unsigned vic_444_format(Pixel444 format)
{
    switch (format) {
    case Pixel444::nv24: return 62;
    case Pixel444::p410: return 76;
    case Pixel444::p412: return 93;
    }
    throw std::invalid_argument("invalid VIC 4:4:4 pixel format");
}

static Vic42Config config_444_to_420(Linear444 source, const Linear420View &destination,
                                    Pixel420 format, VicRect crop, unsigned input_flags, VicTransform transform)
{
    if (format != Pixel420::nv12 &&
        (format != Pixel420::p012 || source.format != Pixel444::p412 || transform.color))
        throw std::invalid_argument("unsupported VIC 4:4:4 conversion target");
    const auto target_bytes = format == Pixel420::p012 ? 2U : 1U;
    if (crop.left > crop.right || crop.top > crop.bottom ||
        crop.right >= source.width || crop.bottom >= source.height ||
        (crop.left | crop.top | (crop.right + 1) | (crop.bottom + 1)) % 2)
        throw std::invalid_argument("invalid VIC 4:4:4 source rectangle");
    const auto &target = destination.layout;
    const auto bytes = sample_bytes(source.format);
    const auto chroma_pitch = destination.chroma ? destination.chroma_pitch : target.stride;
    const auto width = transform.transpose ? target.height : target.width;
    const auto height = transform.transpose ? target.width : target.height;
    auto config = copy_config(crop, width, height, transform);
    // For 4:4:4 input NVIDIA selects NV21 lanes for NV12 output.
    // The P412 reference also centers output chroma vertically at identity.
    const auto siting = transform || source.format == Pixel444::p412 ? vertical_centered_chroma : 0;
    const auto output_format = format == Pixel420::nv12 ? nv21 : vic_format(format);
    write_le(config, 0x20, surface_geometry(output_format | siting, width, height));
    write_le(config, 0x28, output_planes(target.stride / target_bytes, target.plane_rows(),
                                         chroma_pitch / (2 * target_bytes), transform));
    write_le(config, 0xd0, surface_geometry(vic_444_format(source.format) | input_flags | siting,
                                            source.width, source.height));
    write_le(config, 0xd8, plane_geometry(source.stride / bytes, source.height,
                                         source.chroma_stride / (2 * bytes), source.height));
    // The 4:4:4 selectors and NV21 output route Y, Cb, Cr in that order.
    if (transform.color)
        write_color_matrix(config, *transform.color, source.format == Pixel444::nv24 ? 4 * 255 : 1023,
                           /*cb_lane=*/1);
    return config;
}

void Vic42::blit_444_to_420(std::shared_ptr<GemBuffer> source, Linear444 source_layout,
                             Linear420View destination, Pixel420 format, VicRect source_region, VicTransform transform)
{
    const auto target = linear_planes(destination, format);
    const auto config = config_444_to_420(source_layout, destination, format, source_region, 2U << 19, transform);
    submit(config, target, {std::move(source), source_layout.luma_size(), source_layout.chroma_size()});
}

void Vic42::blit_444_to_420(std::shared_ptr<GemBuffer> luma, std::shared_ptr<GemBuffer> chroma,
                             BlockLinear444 source_layout, Linear420View destination, Pixel420 format,
                             VicRect source_region, VicTransform transform)
{
    const auto target = linear_planes(destination, format);
    const auto luma_size = source_layout.luma_size();
    const auto chroma_size = source_layout.chroma_size(bool(chroma));
    const Linear444 geometry{source_layout.width, source_layout.height, source_layout.stride,
                              source_layout.chroma_stride, source_layout.format};
    const auto config = config_444_to_420(geometry, destination, format, source_region,
                                           block_linear | (source_layout.block_height << 15) | (2U << 19), transform);
    submit(config, target, {std::move(luma), luma_size, chroma_size, source_layout.uv_offset,
                             DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT, std::move(chroma)});
}

void Vic42::tile_444(std::shared_ptr<GemBuffer> source, Linear444 source_layout,
                     std::shared_ptr<GemBuffer> destination, BlockLinear444 destination_layout)
{
    if (source_layout.format != destination_layout.format ||
        source_layout.width != destination_layout.width || source_layout.height != destination_layout.height)
        throw std::invalid_argument("VIC 4:4:4 upload requires matching input and output formats and dimensions");
    const auto source_y = source_layout.luma_size();
    const auto source_uv = source_layout.chroma_size();
    const auto target_y = destination_layout.luma_size();
    const auto target_uv = destination_layout.chroma_size();
    const auto width = source_layout.width;
    const auto height = source_layout.height;
    const auto bytes = sample_bytes(source_layout.format);
    const auto format = vic_444_format(source_layout.format);
    auto config = copy_config({0, 0, width - 1, height - 1}, width, height);
    write_le(config, 0x20, surface_geometry(format | block_linear |
             (destination_layout.block_height << 15), width, height));
    write_le(config, 0x28, plane_geometry(destination_layout.stride / bytes, height,
             destination_layout.chroma_stride / (2 * bytes), height));
    write_le(config, 0xd0, surface_geometry(format | (2U << 19), width, height));
    write_le(config, 0xd8, plane_geometry(source_layout.stride / bytes, height,
             source_layout.chroma_stride / (2 * bytes), height));
    submit(config, {std::move(destination), target_y, target_uv, destination_layout.uv_offset,
                    DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT},
           {std::move(source), source_y, source_uv});
}

void Vic42::detile_444(std::shared_ptr<GemBuffer> luma, std::shared_ptr<GemBuffer> chroma,
                       BlockLinear444 source_layout, std::shared_ptr<GemBuffer> destination,
                       Linear444 destination_layout, std::optional<VicRect> source_region)
{
    const auto source_y = source_layout.luma_size();
    const auto source_uv = source_layout.chroma_size(bool(chroma));
    const auto target_y = destination_layout.luma_size();
    const auto target_uv = destination_layout.chroma_size();
    const auto width = destination_layout.width;
    const auto height = destination_layout.height;
    const auto crop = source_region.value_or(VicRect{0, 0, source_layout.width - 1, source_layout.height - 1});
    if (source_layout.format != destination_layout.format || crop.left > crop.right || crop.top > crop.bottom ||
        crop.right >= source_layout.width || crop.bottom >= source_layout.height ||
        crop.right - crop.left + 1 != width || crop.bottom - crop.top + 1 != height)
        throw std::invalid_argument("invalid VIC 4:4:4 readback format or crop");
    const auto bytes = sample_bytes(source_layout.format);
    const auto format = vic_444_format(source_layout.format);
    auto config = copy_config(crop, width, height);
    write_le(config, 0x20, surface_geometry(format, width, height));
    write_le(config, 0x28, plane_geometry(destination_layout.stride / bytes, height,
             destination_layout.chroma_stride / (2 * bytes), height));
    write_le(config, 0xd0, surface_geometry(format | block_linear |
             (source_layout.block_height << 15) | (2U << 19), source_layout.width, source_layout.height));
    write_le(config, 0xd8, plane_geometry(source_layout.stride / bytes, source_layout.height,
             source_layout.chroma_stride / (2 * bytes), source_layout.height));
    submit(config, {std::move(destination), target_y, target_uv},
           {std::move(luma), source_y, source_uv, source_layout.uv_offset,
            DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT, std::move(chroma)});
}

void Vic42::submit(const Vic42Config &config, const Planes &destination, const Planes &source,
                   std::uint32_t output_syncobj, const VicInputDependency *dependency)
{
    const auto validate = [](const Planes &planes) {
        if (!planes.buffer || planes.buffer->size() < planes.extent())
            throw std::invalid_argument("VIC luma buffer is smaller than its layout");
        if (planes.separate_chroma && (planes.separate_chroma == planes.buffer ||
            planes.uv() > planes.separate_chroma->size() ||
            planes.chroma > planes.separate_chroma->size() - planes.uv()))
            throw std::invalid_argument("invalid separate VIC chroma buffer");
    };
    if (dependency && (!dependency->syncpoint || dependency->device.get() != &engine_->device()))
        throw std::invalid_argument("VIC dependency belongs to a different DRM device");
    validate(destination);
    if (source.luma) {
        validate(source);
        if (source.buffer == destination.buffer || source.buffer == destination.separate_chroma ||
            (source.separate_chroma && (source.separate_chroma == destination.buffer ||
                                       source.separate_chroma == destination.separate_chroma)))
            throw std::invalid_argument("VIC input and output alias the same buffer");
    }
    std::lock_guard lock(mutex_);
    if (pending_destination_)
        throw std::logic_error("VIC session has an unresolved job");

    auto destination_use = destination.buffer->access_.reserve();
    std::optional<BackingAccess::Reservation> destination_chroma_use, source_use, chroma_use;
    if (destination.separate_chroma)
        destination_chroma_use.emplace(destination.separate_chroma->access_.reserve());
    if (source.luma)
        source_use.emplace(source.buffer->access_.reserve());
    if (source.separate_chroma)
        chroma_use.emplace(source.separate_chroma->access_.reserve());

    auto target = std::make_unique<ChannelMapping>(engine_, destination.buffer,
                                                    DRM_TEGRA_CHANNEL_MAP_WRITE);
    std::unique_ptr<ChannelMapping> target_chroma, input, chroma;
    if (destination.separate_chroma)
        target_chroma = std::make_unique<ChannelMapping>(engine_, destination.separate_chroma,
                                                         DRM_TEGRA_CHANNEL_MAP_WRITE);
    if (source.luma)
        input = std::make_unique<ChannelMapping>(engine_, source.buffer, DRM_TEGRA_CHANNEL_MAP_READ);
    if (source.separate_chroma)
        chroma = std::make_unique<ChannelMapping>(engine_, source.separate_chroma, DRM_TEGRA_CHANNEL_MAP_READ);
    {
        auto map = config_->map_cpu();
        std::copy(config.begin(), config.end(), map.data());
        map.finish();
    }
    Gather gather(40);
    write_method(gather, application_id, 1);
    write_method(gather, control, (vic42_config_size / 16) << 16);
    write_address(gather, config_offset, config_map_.range(0, config.size()));
    write_address(gather, filter_offset, filter_map_.range(0, filters_->size()));
    write_address(gather, output_luma, target->range(destination.luma_offset, destination.luma), destination.relocation_flags);
    if (destination.chroma) {
        const auto &uv_mapping = target_chroma ? *target_chroma : *target;
        write_address(gather, output_chroma, uv_mapping.range(destination.uv(), destination.chroma),
                      destination.relocation_flags);
    }
    if (input) {
        write_address(gather, input_luma, input->range(source.luma_offset, source.luma), source.relocation_flags);
        if (source.chroma) {
            const auto &uv_mapping = chroma ? *chroma : *input;
            write_address(gather, input_chroma, uv_mapping.range(source.uv(), source.chroma),
                          source.relocation_flags);
        }
    }
    write_method(gather, execute, 1U << 8);
    gather.append(syncpoint_write);
    gather.append(increment_on_engine_done | syncpoint_.id());

    std::array<drm_tegra_submit_cmd, 2> commands{};
    unsigned num_commands = 0;
    if (dependency) {
#ifdef DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT
        auto &wait = commands[num_commands++];
        wait.type = DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT;
        wait.wait_syncpt.id = dependency->syncpoint->id();
        wait.wait_syncpt.value = dependency->threshold;
#else
        throw std::runtime_error("VIC dependency requires the DRM Tegra absolute-wait command");
#endif
    }
    auto &command = commands[num_commands++];
    command.type = DRM_TEGRA_SUBMIT_CMD_GATHER_UPTR;
    command.gather_uptr.words = gather.words().size();
    drm_tegra_channel_submit submit{};
    submit.context = engine_->channel().id();
    submit.syncobj_out = output_syncobj;
    submit.num_bufs = gather.relocations().size();
    submit.num_cmds = num_commands;
    submit.gather_data_words = command.gather_uptr.words;
    submit.bufs_ptr = reinterpret_cast<std::uintptr_t>(gather.relocations().data());
    submit.cmds_ptr = reinterpret_cast<std::uintptr_t>(commands.data());
    submit.gather_data_ptr = reinterpret_cast<std::uintptr_t>(gather.words().data());
    submit.syncpt.id = syncpoint_.id();
    submit.syncpt.increments = 1;

    if (dependency)
        pending_dependency_ = dependency->syncpoint;
    pending_destination_ = std::move(target);
    pending_destination_chroma_ = std::move(target_chroma);
    pending_source_ = std::move(input);
    pending_chroma_ = std::move(chroma);
    std::exception_ptr observation_error;
    try {
        if (engine_->device().ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit VIC operation");
        if (dependency && dependency->pending_after_submit) {
            try {
                *dependency->pending_after_submit =
                    !dependency->syncpoint->wait(dependency->threshold, std::chrono::nanoseconds::zero());
            } catch (...) {
                observation_error = std::current_exception();
            }
        }
        if (!syncpoint_.wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("VIC completion timed out");
    } catch (...) {
        // A failed or timed-out submit can already be in the channel. The
        // job keeps the objects pinned in the kernel. Block CPU or engine
        // reuse of either backing even if this session is destroyed.
        destination_use.poison();
        if (destination_chroma_use)
            destination_chroma_use->poison();
        if (source_use)
            source_use->poison();
        if (chroma_use)
            chroma_use->poison();
        throw;
    }
    pending_chroma_.reset();
    pending_source_.reset();
    pending_destination_chroma_.reset();
    pending_destination_.reset();
    pending_dependency_.reset();
    if (observation_error)
        std::rethrow_exception(observation_error);
}

}  // namespace tegra
