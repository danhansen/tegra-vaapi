#include "va_state.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>

namespace tegra::va {

namespace {
struct CodedBufferOverflow {};

P010Layout p010_layout(Nv12Layout layout)
{
    return {layout.width, layout.height, layout.stride, layout.luma_offset, layout.chroma_offset, layout.storage_rows};
}

bool needs_vic_linear_staging(const Surface &surface)
{
    return surface.imported_linear &&
        (surface.format == SurfaceFormat{Pixel420::p010} || surface.format == SurfaceFormat{Pixel420::p012}) &&
        surface.layout.height % 8;
}

Linear420View padded_vic_backing(const std::shared_ptr<DrmDevice> &device, const Nv12Layout &visible,
                                  GemBuffer::Usage usage = GemBuffer::Usage::general)
{
    Nv12Layout layout{visible.width, visible.height, visible.stride};
    layout.align_plane_rows();
    return {layout, std::make_shared<GemBuffer>(device, layout.size(), usage)};
}

bool aliases_linear_storage(const Linear420View &source, const Linear420View &target)
{
    const auto aliases = [&](const std::shared_ptr<GemBuffer> &plane) {
        return plane && (plane == target.luma || plane == target.chroma);
    };
    return aliases(source.luma) || aliases(source.chroma);
}

// Work on logical rows only. A PRIME object can contain other data in
// addition to the two image planes described by the caller.
void copy_visible_high_depth(const Linear420View &source, const Linear420View &destination,
                             bool extend_edges = false)
{
    auto source_y = source.luma->map_cpu(GemBuffer::CpuAccess::read);
    auto target_y = destination.luma->map_cpu(GemBuffer::CpuAccess::write);
    std::optional<GemBuffer::CpuMap> source_uv, target_uv;
    if (source.chroma)
        source_uv.emplace(source.chroma->map_cpu(GemBuffer::CpuAccess::read));
    if (destination.chroma)
        target_uv.emplace(destination.chroma->map_cpu(GemBuffer::CpuAccess::write));
    const auto &layout = source.layout;
    const auto &target = destination.layout;
    for (unsigned plane = 0; plane < 2; ++plane) {
        const bool separate_source = plane && source_uv;
        const bool separate_target = plane && target_uv;
        const auto *from = separate_source ? source_uv->data() + layout.chroma_offset
            : source_y.data() + (plane ? layout.uv_offset() : layout.luma_offset);
        auto *to = separate_target ? target_uv->data() + target.chroma_offset
            : target_y.data() + (plane ? target.uv_offset() : target.luma_offset);
        const auto from_pitch = separate_source ? source.chroma_pitch : layout.stride;
        const auto to_pitch = separate_target ? destination.chroma_pitch : target.stride;
        const auto visible_rows = layout.height >> plane;
        const auto rows = extend_edges ? target.height >> plane : visible_rows;
        const unsigned visible_bytes = 2 * layout.width;
        const unsigned unit = 2U << plane;
        for (unsigned row = 0; row < rows; ++row) {
            const auto *src = from + std::size_t(std::min(row, visible_rows - 1)) * from_pitch;
            auto *dst = to + std::size_t(row) * to_pitch;
            std::memcpy(dst, src, visible_bytes);
            if (extend_edges)
                for (unsigned x = visible_bytes; x < 2 * target.width; x += unit)
                    std::memcpy(dst + x, src + visible_bytes - unit, unit);
        }
    }
    if (target_uv)
        target_uv->finish();
    target_y.finish();
    if (source_uv)
        source_uv->finish();
    source_y.finish();
}

void copy_jpeg_plane(const std::shared_ptr<GemBuffer> &plane, unsigned pitch, unsigned width, unsigned height,
                     std::byte *dst, unsigned dst_pitch)
{
    auto map = plane->map_cpu(GemBuffer::CpuAccess::read);
    for (unsigned row = 0; row < height; ++row)
        std::memcpy(dst + row * dst_pitch, map.data() + row * pitch, width);
    map.finish();
}

void jpeg_to_semiplanar(const NvjpgDecoded &jpeg, const std::shared_ptr<GemBuffer> &linear,
                        unsigned y_pitch, unsigned uv_pitch, std::size_t uv_offset, std::size_t y_offset = 0)
{
    auto out = linear->map_cpu(GemBuffer::CpuAccess::write);
    const auto &native = jpeg.layout;
    copy_jpeg_plane(jpeg.y, native.y_pitch, native.width, native.height, out.data() + y_offset, y_pitch);
    auto u = jpeg.u->map_cpu(GemBuffer::CpuAccess::read);
    auto v = jpeg.v->map_cpu(GemBuffer::CpuAccess::read);
    auto *uv = out.data() + uv_offset;
    for (unsigned row = 0; row < native.chroma_height; ++row)
        for (unsigned x = 0; x < native.chroma_width; ++x) {
            uv[row * uv_pitch + 2 * x] = u.data()[row * native.uv_pitch + x];
            uv[row * uv_pitch + 2 * x + 1] = v.data()[row * native.uv_pitch + x];
        }
    v.finish();
    u.finish();
    out.finish();
}

// XBAR sector layout for the native, fenced NVDEC 4:4:4 surface.
std::size_t xbar_row_offset(unsigned y, unsigned pitch, unsigned block_height)
{
    const auto rows = 8U << block_height;
    return std::size_t(y / rows) * pitch * rows + (y % rows / 8) * 512 +
           (y % 8 / 4) * 128 + (y % 4) * 16;
}

unsigned xbar_column_offset(unsigned byte, unsigned block_height)
{
    return (byte / 64) * (512U << block_height) + (byte % 64 / 32) * 256 +
           (byte % 32 / 16) * 64 + byte % 16;
}

void pack_y412(std::byte *destination, const std::byte *y, const std::byte *uv)
{
    std::memcpy(destination, uv, 2);
    std::memcpy(destination + 2, y, 2);
    std::memcpy(destination + 4, uv + 2, 2);
    destination[6] = std::byte{0xf0};
    destination[7] = std::byte{0xff};
}

void download_tiled_y412(const TiledSurface &tiled, const Linear444 &visible,
                         std::byte *data, unsigned pitch)
{
    if (!tiled.video_444)
        throw std::invalid_argument("missing native HEVC 4:4:4 surface");
    const auto &native = *tiled.video_444;
    if (native.format != Pixel444::p412 || visible.width > native.width ||
        visible.height > native.height ||
        tiled.pixels->size() < native.uv_offset + native.chroma_size())
        throw std::invalid_argument("invalid native HEVC 12-bit readback extent");
    auto source = tiled.pixels->map_cpu(GemBuffer::CpuAccess::read);
    for (unsigned row = 0; row < visible.height; ++row) {
        const auto *y = source.data() + xbar_row_offset(row, native.stride, native.block_height);
        const auto *uv = source.data() + native.uv_offset +
                         xbar_row_offset(row, native.chroma_stride, native.block_height);
        auto *out = data + row * pitch;
        for (unsigned x = 0; x < visible.width; ++x)
            pack_y412(out + 8 * x, y + xbar_column_offset(2 * x, native.block_height),
                      uv + xbar_column_offset(4 * x, native.block_height));
    }
    source.finish();
}

void download_y412(const Surface &surface, std::byte *data, unsigned pitch)
{
    const auto layout = surface.linear_444();
    if (surface.tiled) {
        download_tiled_y412(*surface.tiled, layout, data, pitch);
        return;
    }
    std::optional<GemBuffer::CpuMap> map;
    if (surface.backing)
        map.emplace(surface.backing->map_cpu(GemBuffer::CpuAccess::read));
    const std::byte zero[4]{};
    for (unsigned row = 0; row < layout.height; ++row) {
        const auto *y = map ? map->data() + row * layout.stride : nullptr;
        const auto *uv = map ? map->data() + layout.luma_size() + row * layout.chroma_stride : nullptr;
        auto *out = data + row * pitch;
        for (unsigned x = 0; x < layout.width; ++x)
            pack_y412(out + 8 * x, y ? y + 2 * x : zero, uv ? uv + 4 * x : zero);
    }
    if (map)
        map->finish();
}

void unpack_y412(const std::byte *data, unsigned pitch, std::byte *destination, Linear444 layout)
{
    auto *chroma = destination + layout.luma_size();
    for (unsigned row = 0; row < layout.height; ++row) {
        const auto *packed = data + row * std::size_t(pitch);
        auto *y = destination + row * layout.stride;
        auto *uv = chroma + row * layout.chroma_stride;
        for (unsigned x = 0; x < layout.width; ++x) {
            const auto *pixel = packed + 8 * x;
            std::memcpy(y + 2 * x, pixel + 2, 2);
            std::memcpy(uv + 4 * x, pixel, 2);
            std::memcpy(uv + 4 * x + 2, pixel + 4, 2);
        }
    }
}

bool engine_available(const std::shared_ptr<DrmDevice> &device, unsigned engine)
{
    try {
        Channel channel(device->ioctl(), engine);
        return channel.version() == 0x19 &&
               (channel.capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT);
    } catch (const std::system_error &) {
        return false;
    }
}
}

Display::Display(int fd) : Display(DrmDevice::from_libva_fd(fd)) {}

Display::Display(std::shared_ptr<DrmDevice> drm)
    : device(std::move(drm)), h264_available(engine_available(device, 0xf0)),
      encode_available(engine_available(device, 0x21)),
      jpeg_available(engine_available(device, 0xc0)), vic_(device),
      worker_(&Display::process, this, false) {}

Display::~Display()
{
    {
        std::lock_guard lock(mutex);
        stopping_ = true;
    }
    ready_.notify_all();
    worker_.join();
    if (encode_worker_.joinable())
        encode_worker_.join();
}

std::shared_ptr<GemBuffer> Display::allocate(Nv12Layout layout, GemBuffer::Usage usage)
{
    return std::make_shared<GemBuffer>(device, layout.size(), usage);
}

std::shared_ptr<GemBuffer> Display::make_prime_projection(const Surface &surface)
{
    auto linear = allocate(surface.layout);
    const auto layout = surface.layout;
    detile(surface, linear, layout, VicRect{0, 0, layout.width - 1, layout.height - 1});
    return linear;
}

std::shared_ptr<GemBuffer> Display::make_y412_projection(const Surface &surface)
{
    const auto pitch = 8 * surface.layout.width;
    auto result = std::make_shared<GemBuffer>(device, std::size_t(pitch) * surface.layout.height,
                                              GemBuffer::Usage::cpu_read);
    auto map = result->map_cpu();
    download_y412(surface, map.data(), pitch);
    map.finish();
    return result;
}

void Display::detile(const Surface &surface, const std::shared_ptr<GemBuffer> &linear,
                     Nv12Layout layout, std::optional<VicRect> region)
{
    detile(*surface.tiled, surface.format, linear, layout, region);
}

void Display::detile(const TiledSurface &tiled, SurfaceFormat format, const std::shared_ptr<GemBuffer> &linear,
                     Nv12Layout layout, std::optional<VicRect> region)
{
    detile(tiled, {layout, linear}, std::get<Pixel420>(format), region, {});
}

void Display::detile(const TiledSurface &tiled, Linear420View target, Pixel420 format,
                     std::optional<VicRect> region, VicTransform transform)
{
    if (tiled.vp9)
        tiled.vp9->blit(vic_, std::move(target), format, region, transform);
    else if (tiled.vp8)
        tiled.vp8->blit(vic_, std::move(target), format, region, transform);
    else if (tiled.mpeg2)
        tiled.mpeg2->blit(vic_, std::move(target), format, region, transform);
    else if (tiled.hevc_reconstruction)
        tiled.hevc_reconstruction->blit(vic_, std::move(target), format, region, transform);
    else
        vic_.blit_tiled_420(tiled.pixels, tiled.vp9_encode_chroma, tiled.layout,
                            std::move(target), format, region, transform);
}

void Display::detile_444(const TiledSurface &tiled, const std::shared_ptr<GemBuffer> &linear,
                         Linear444 layout)
{
    const VicRect region{0, 0, layout.width - 1, layout.height - 1};
    if (tiled.jpeg)
        jpeg_to_semiplanar(*tiled.jpeg, linear, layout.stride, layout.chroma_stride, layout.luma_size());
    else if (tiled.video_444)
        vic_.detile_444(tiled.pixels, {}, *tiled.video_444, linear, layout, region);
    else
        tiled.hevc_reconstruction->detile(vic_, linear, layout, region);
}

std::shared_ptr<GemBuffer> Display::allocate_native(const BlockLinear420 &layout)
{
    return std::make_shared<GemBuffer>(device, layout.uv_offset + layout.chroma_size());
}

std::shared_ptr<GemBuffer> Display::store_native(const Surface &surface, const std::shared_ptr<GemBuffer> &linear)
{
    const auto &native = *surface.native_layout;
    auto destination = surface.sharing == Surface::Sharing::native_allocation
        ? allocate_native(native) : surface.backing;
    if (native.format == Pixel420::p012)
        vic_.tile_p012(linear, p010_layout(surface.layout), destination, native);
    else if (native.format == Pixel420::p010)
        vic_.tile_p010(linear, p010_layout(surface.layout), destination, native);
    else
        vic_.tile_420(linear, surface.layout, destination, native);
    return destination;
}

std::shared_ptr<GemBuffer> Display::linear_pixels(const Surface &surface)
{
    if (surface.split) {
        const auto view = surface.linear_view(surface.backing);
        if (needs_vic_linear_staging(surface)) {
            // HEVC will pad this visible copy before the VIC upload. Avoid
            // an earlier VIC read directly from the imported planes.
            auto linear = std::make_shared<GemBuffer>(device, surface.layout.size(), GemBuffer::Usage::cpu_read);
            copy_visible_high_depth(view, {surface.layout, linear});
            return linear;
        }
        auto linear = allocate(surface.layout);
        const auto pixels = std::get<Pixel420>(surface.format);
        vic_.blit_linear_420(view, {surface.layout, linear}, pixels, pixels);
        return linear;
    }
    if (surface.imported_y412) {
        const auto layout = surface.linear_444();
        auto linear = std::make_shared<GemBuffer>(device, layout.size(), GemBuffer::Usage::cpu_read);
        auto packed = surface.backing->map_cpu(GemBuffer::CpuAccess::read);
        auto output = linear->map_cpu(GemBuffer::CpuAccess::write);
        unpack_y412(packed.data() + surface.imported_y412->offset, surface.imported_y412->pitch,
                    output.data(), layout);
        output.finish();
        packed.finish();
        return linear;
    }
    if (surface.backing && !surface.native_layout)
        return surface.backing;
    if (surface.full_chroma()) {
        const auto layout = surface.linear_444();
        auto linear = std::make_shared<GemBuffer>(device, layout.size());
        if (surface.tiled)
            detile_444(*surface.tiled, linear, layout);
        return linear;
    }
    auto linear = allocate(surface.layout);
    if (surface.native_layout && surface.backing)
        detile(TiledSurface{surface.backing, *surface.native_layout}, surface.format, linear, surface.layout, std::nullopt);
    else if (surface.tiled)
        detile(surface, linear, surface.layout,
               VicRect{0, 0, surface.layout.width - 1, surface.layout.height - 1});
    return linear;
}

std::shared_ptr<GemBuffer> Display::pad_hevc_source(const Surface &source, Nv12Layout coded,
                                                    std::shared_ptr<GemBuffer> &staging)
{
    const auto visible = source.layout;
    const auto prepared = source.private_hevc_encode_layout();
    if (prepared && source.backing && !source.tiled && source.backing->size() >= coded.size() &&
        prepared->width == coded.width && prepared->height == coded.height) {
        if (!source.hevc_edges_ready) {
            // The display worker owns this unexported surface until encode
            // completes. VPP wrote its visible rows; extend only the edges.
            auto map = source.backing->map_cpu(GemBuffer::CpuAccess::read_write);
            copy_hevc_420_edges(map.data(), source.backing->size(), visible, map.data(),
                                source.backing->size(), coded, source.format == SurfaceFormat{Pixel420::p010}, false);
            map.finish();
        }
        return source.backing;
    }
    // Caller-owned split planes can have different pitches and no safe
    // bottom padding. Gather them directly into the final encoder staging
    // layout instead of reading a full intermediate copy back on the CPU.
    if (source.split && needs_vic_linear_staging(source) &&
        source.format == SurfaceFormat{Pixel420::p010}) {
        if (visible.width > coded.width || visible.height > coded.height)
            throw std::invalid_argument("HEVC input exceeds coded extent");
        if (!staging)
            staging = allocate(coded);
        copy_visible_high_depth(source.linear_view(source.backing), {coded, staging}, true);
        return staging;
    }
    auto linear = linear_pixels(source);
    if (visible.width == coded.width && visible.height == coded.height && visible.stride == coded.stride &&
        !visible.luma_offset && !visible.chroma_offset)
        return linear;
    if (!staging)
        staging = allocate(coded);
    const VicRect content{0, 0, visible.width - 1, visible.height - 1};
    const bool high_depth = source.format == SurfaceFormat{Pixel420::p010};
    // VIC4.2 faulted while copying a P010 input into a taller linear
    // encode staging surface. Copy and extend those rows together on the CPU.
    const bool copy_visible = high_depth && visible.height < coded.height;
    if (!copy_visible) {
        if (high_depth)
            vic_.blit_p010(linear, p010_layout(visible), staging, p010_layout(coded), content, content);
        else
            vic_.blit_nv12(linear, visible, staging, coded, content, content);
        if (visible.width == coded.width && visible.height == coded.height)
            return staging;
    }

    auto input = linear->map_cpu(GemBuffer::CpuAccess::read);
    // The right-edge-only update can share a cache line with VIC output.
    const auto access = copy_visible ? GemBuffer::CpuAccess::write : GemBuffer::CpuAccess::read_write;
    auto output = staging->map_cpu(access);
    copy_hevc_420_edges(input.data(), linear->size(), visible, output.data(), staging->size(),
                        coded, high_depth, copy_visible);
    output.finish();
    input.finish();
    return staging;
}

std::shared_ptr<GemBuffer> Display::pad_444_source(const Surface &source, Linear444 coded,
                                                    std::shared_ptr<GemBuffer> &staging)
{
    auto linear = linear_pixels(source);
    const auto visible = source.linear_444();
    if (source.padded_444_upload && visible.luma_size() == coded.luma_size() &&
        coded.width >= visible.width && coded.width <= ((visible.width + 31U) & ~31U) &&
        visible.stride == coded.stride && visible.chroma_stride == coded.chroma_stride)
        return linear;
    if (visible.luma_size() == coded.luma_size() && visible.width == coded.width && visible.height == coded.height &&
        visible.stride == coded.stride && visible.chroma_stride == coded.chroma_stride)
        return linear;
    if (!staging)
        staging = std::make_shared<GemBuffer>(device, coded.size());
    auto input = linear->map_cpu(GemBuffer::CpuAccess::read);
    auto output = staging->map_cpu(GemBuffer::CpuAccess::write);
    const auto bytes = sample_bytes(visible.format);
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto source_offset = plane ? visible.luma_size() : 0;
        const auto coded_offset = plane ? coded.luma_size() : 0;
        const auto source_pitch = plane ? visible.chroma_stride : visible.stride;
        const auto coded_pitch = plane ? coded.chroma_stride : coded.stride;
        const auto unit = bytes * (plane + 1);
        const auto visible_bytes = visible.width * unit;
        for (unsigned row = 0; row < coded.height; ++row) {
            const auto *from = input.data() + source_offset + std::min(row, visible.height - 1) * source_pitch;
            auto *to = output.data() + coded_offset + row * coded_pitch;
            std::memcpy(to, from, visible_bytes);
            for (unsigned x = visible_bytes; x < coded.width * unit; x += unit)
                std::memcpy(to + x, from + visible_bytes - unit, unit);
        }
    }
    output.finish();
    input.finish();
    return staging;
}

std::shared_ptr<GemBuffer> Display::transfer_444(const Surface &surface, Image &image, bool upload)
{
    const auto layout = surface.linear_444(upload);
    if (surface.imported_y412) {
        auto map = surface.backing->map_cpu();
        const auto &external = *surface.imported_y412;
        auto *data = image.buffer->bytes.data();
        for (unsigned row = 0; row < layout.height; ++row) {
            auto *packed = map.data() + external.offset + std::size_t(row) * external.pitch;
            auto *image_row = data + row * image.layout.pitches[0];
            if (upload)
                std::memcpy(packed, image_row, 8 * layout.width);
            else
                std::memcpy(image_row, packed, 8 * layout.width);
        }
        map.finish();
        return surface.backing;
    }
    if (!upload && layout.format == Pixel444::p412) {
        download_y412(surface, image.buffer->bytes.data(), image.layout.pitches[0]);
        return {};
    }
    std::unique_lock readback(readback_mutex_, std::defer_lock);
    auto linear = surface.backing;
    if (upload) {
        if (!linear || linear->poisoned() || linear->size() < layout.size())
            linear = std::make_shared<GemBuffer>(device, layout.size());
    } else if (!linear && surface.tiled) {
        readback.lock();
        if (readback_ && readback_->poisoned())
            throw std::runtime_error("VIC readback staging buffer has an unresolved job");
        if (!readback_ || readback_->size() < layout.size())
            readback_ = std::make_shared<GemBuffer>(device, layout.size());
        detile_444(*surface.tiled, readback_, layout);
        linear = readback_;
    } else if (!linear) {
        linear = std::make_shared<GemBuffer>(device, layout.size());
    }

    auto map = linear->map_cpu();
    auto *data = image.buffer->bytes.data();
    const auto uv_offset = layout.luma_size();
    const auto &va = image.layout;
    if (layout.format == Pixel444::p412) {
        unpack_y412(data, va.pitches[0], map.data(), layout);
        map.finish();
        return linear;
    }
    for (unsigned row = 0; row < layout.height; ++row) {
        auto *y = map.data() + row * layout.stride;
        auto *uv = map.data() + uv_offset + row * layout.chroma_stride;
        auto *packed = data + row * va.pitches[0];
        if (layout.format == Pixel444::nv24) {
            auto *u = data + va.offsets[1] + row * va.pitches[1];
            auto *v = data + va.offsets[2] + row * va.pitches[2];
            if (upload)
                std::memcpy(y, packed, layout.width);
            else
                std::memcpy(packed, y, layout.width);
            for (unsigned x = 0; x < layout.width; ++x) {
                if (upload) {
                    uv[2 * x] = u[x];
                    uv[2 * x + 1] = v[x];
                } else {
                    u[x] = uv[2 * x];
                    v[x] = uv[2 * x + 1];
                }
            }
        } else {
            // Y410 stores U, Y, V and opaque A in a little-endian 32-bit word.
            // P410 stores each 10-bit sample in the high bits of a 16-bit word.
            for (unsigned x = 0; x < layout.width; ++x) {
                auto copy_sample = [](std::byte *sample, unsigned value) {
                    sample[0] = static_cast<std::byte>(value << 6);
                    sample[1] = static_cast<std::byte>(value >> 2);
                };
                auto load_sample = [](const std::byte *sample) {
                    return (std::to_integer<unsigned>(sample[1]) << 2) |
                           (std::to_integer<unsigned>(sample[0]) >> 6);
                };
                if (upload) {
                    unsigned pixel = 0;
                    for (unsigned b = 0; b < 4; ++b)
                        pixel |= std::to_integer<unsigned>(packed[4 * x + b]) << (8 * b);
                    copy_sample(y + 2 * x, (pixel >> 10) & 1023);
                    copy_sample(uv + 4 * x, pixel & 1023);
                    copy_sample(uv + 4 * x + 2, (pixel >> 20) & 1023);
                } else {
                    const unsigned pixel = load_sample(uv + 4 * x) | (load_sample(y + 2 * x) << 10) |
                        (load_sample(uv + 4 * x + 2) << 20) | (3U << 30);
                    for (unsigned b = 0; b < 4; ++b)
                        packed[4 * x + b] = static_cast<std::byte>(pixel >> (8 * b));
                }
            }
        }
    }
    if (upload && layout.storage_height) {
        // Complete the encoder rectangle in the same access as the image upload.
        const unsigned width = (layout.width + 31U) & ~31U;
        for (unsigned plane = 0; plane < 2; ++plane) {
            const auto unit = (plane + 1) * sample_bytes(layout.format);
            const auto pitch = plane ? layout.chroma_stride : layout.stride;
            auto *base = map.data() + (plane ? uv_offset : 0);
            if (width > layout.width) {
                for (unsigned y = 0; y < layout.height; ++y) {
                    auto *row = base + std::size_t(y) * pitch;
                    for (unsigned x = layout.width; x < width; ++x)
                        std::memcpy(row + x * unit, row + (layout.width - 1) * unit, unit);
                }
            }
            const auto *last = base + std::size_t(layout.height - 1) * pitch;
            for (unsigned y = layout.height; y < layout.storage_height; ++y)
                std::memcpy(base + std::size_t(y) * pitch, last, width * unit);
        }
    }
    map.finish();
    return linear;
}

void Display::download_jpeg(const Surface &surface, Image &image)
{
    const auto &layout = image.layout;
    if (!surface.tiled || !surface.tiled->jpeg)
        throw std::invalid_argument("JPEG planar surface has no decoded picture");
    const auto &jpeg = *surface.tiled->jpeg;
    const auto &native = jpeg.layout;
    auto *buffer = image.buffer->bytes.data();
    copy_jpeg_plane(jpeg.y, native.y_pitch, native.width, native.height,
                    buffer + layout.offsets[0], layout.pitches[0]);
    if (jpeg.u) {
        copy_jpeg_plane(jpeg.u, native.uv_pitch, native.chroma_width, native.chroma_height,
                        buffer + layout.offsets[1], layout.pitches[1]);
        copy_jpeg_plane(jpeg.v, native.uv_pitch, native.chroma_width, native.chroma_height,
                        buffer + layout.offsets[2], layout.pitches[2]);
    }
}

void Display::release_snapshot(Buffer &image, bool preserve)
{
    if (!image.snapshot_map)
        return;
    auto backing = std::move(image.snapshot);
    auto map = std::move(*image.snapshot_map);
    image.snapshot_map.reset();
    if (preserve)
        std::memcpy(image.bytes.data(), map.data(), image.bytes.size());
    map.finish();
    std::lock_guard lock(readback_mutex_);
    if (!readback_)
        readback_ = std::move(backing);
}

void Display::download_image(const Surface &surface, Buffer &image, unsigned row_bytes)
{
    std::unique_lock lock(readback_mutex_, std::defer_lock);
    auto linear = surface.backing;
    if ((surface.native_layout && linear) || (!linear && surface.tiled)) {
        // The VA metadata lock is released before this call. Keep the staging
        // slot exclusive until the CPU has copied the visible samples.
        lock.lock();
        if (readback_ && readback_->poisoned())
            throw std::runtime_error("VIC readback staging buffer has an unresolved job");
        if (readback_ && readback_->size() < surface.layout.size())
            readback_.reset();
        if (!readback_)
            readback_ = std::make_shared<GemBuffer>(device, surface.layout.size(), GemBuffer::Usage::cpu_read);
        // CPU clients may read the mapped image in any order. Only expose
        // cacheable pixels, with exactly the offsets and pitch VA advertised.
        const Nv12Layout tight{surface.layout.width, surface.layout.height, row_bytes};
        // Qualified up to 720p NV12. Larger downloads and P010 packet
        // consumers still use the staging copy (see xavier-profile-followup).
        constexpr std::size_t max_direct_nv12_pixels = 1280 * 720;
        const bool direct = image.type == VAImageBufferType && readback_->cacheable_cpu_mapping() &&
                            surface.format == SurfaceFormat{Pixel420::nv12} &&
                            std::size_t(tight.width) * tight.height <= max_direct_nv12_pixels &&
                            row_bytes % 256 == 0 && tight.height % 8 == 0 && image.bytes.size() == tight.size();
        const Nv12Layout &layout = direct ? tight : surface.layout;
        const VicRect region{0, 0, surface.layout.width - 1, surface.layout.height - 1};
        if (surface.native_layout && linear)
            detile(TiledSurface{surface.backing, *surface.native_layout}, surface.format, readback_, layout, region);
        else
            detile(surface, readback_, layout, region);
        if (direct) {
            // VIC has completed. The image exclusively owns these pixels
            // until they are materialized for upload or the image is destroyed.
            image.snapshot_map.emplace(readback_->map_cpu());
            image.snapshot = std::move(readback_);
            return;
        }
        linear = readback_;
    }
    if (!linear)
        linear = allocate(surface.layout);
    transfer_linear_image(surface.linear_view(linear), image, row_bytes, false);
}

void Display::transfer_linear_image(const Linear420View &view, Buffer &image, unsigned row_bytes, bool upload)
{
    const auto access = upload ? GemBuffer::CpuAccess::write : GemBuffer::CpuAccess::read;
    auto y = view.luma->map_cpu(access);
    std::optional<GemBuffer::CpuMap> uv;
    if (view.chroma)
        uv.emplace(view.chroma->map_cpu(access));
    const auto &layout = view.layout;
    for (unsigned plane = 0; plane < 2; ++plane) {
        const bool split_uv = plane && uv.has_value();
        auto *base = split_uv ? uv->data() + layout.chroma_offset
                              : y.data() + (plane ? layout.uv_offset() : layout.luma_offset);
        const auto pitch = split_uv ? view.chroma_pitch : layout.stride;
        const auto rows = layout.height >> plane;
        auto *pixels = image.bytes.data() + std::size_t(plane) * layout.height * row_bytes;
        // Large writes suit contiguous planes. Keep reads row-sized: wide
        // copies from write-combined NvMap memory are much slower on Xavier.
        if (upload && pitch == row_bytes) {
            std::memcpy(base, pixels, std::size_t(rows) * row_bytes);
            continue;
        }
        for (unsigned row = 0; row < rows; ++row) {
            auto *mapped = base + std::size_t(row) * pitch;
            auto *pixel = pixels + std::size_t(row) * row_bytes;
            if (upload)
                std::memcpy(mapped, pixel, row_bytes);
            else
                std::memcpy(pixel, mapped, row_bytes);
        }
    }
    if (uv)
        uv->finish();
    y.finish();
}

VAStatus Display::queue(Job job)
{
    if (stopping_ || jobs_.size() >= 64)
        return VA_STATUS_ERROR_HW_BUSY;
    if (job.destination && job.destination->awaiting_field())
        return VA_STATUS_ERROR_SURFACE_BUSY;
    if (job.destination && !job.destination->codec_target() && (job.decode || job.encode))
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (job.source && (job.source->field_incomplete ||
                       (!job.source->pending && job.source->completed_status() != VA_STATUS_SUCCESS)))
        return VA_STATUS_ERROR_OPERATION_FAILED;
    jobs_.push_back(std::move(job));
    auto &queued = jobs_.back();
    if (queued.source)
        ++queued.source->pending;
    if (queued.destination) {
        ++queued.destination->write_epoch;
        queued.destination->field_incomplete = false;
    }
    if (queued.decode) {
        for (auto &ref : queued.decode->refs)
            ++ref.surface->pending;
        queued.destination->scheduled = queued.decode->id();
        queued.destination->scheduled_owner = queued.decode->session;
        queued.destination->scheduled_vp9 = queued.decode->vp9;
    } else if (queued.destination) {
        queued.destination->scheduled = 0;
        queued.destination->scheduled_owner.reset();
        queued.destination->scheduled_vp9.reset();
    }
    if (queued.destination)
        ++queued.destination->pending;
    if (queued.second_view) {
        const auto &pair = std::get<HevcMultiviewData>(queued.decode->data);
        auto &surface = *queued.second_view;
        ++surface.pending;
        ++surface.write_epoch;
        surface.field_incomplete = false;
        surface.scheduled = pair.pictures[1].id;
        surface.scheduled_owner = queued.decode->session;
        surface.scheduled_vp9.reset();
    }
    if (queued.encode) {
        auto &coded = *queued.encode->coded;
        coded.segment = {};
        coded.queued = true;
        if (queued.encode->reference)
            ++queued.encode->reference->pending;
        if (queued.encode->past_anchor)
            ++queued.encode->past_anchor->pending;
    }
    const bool already_mixed = seen_decode_ && seen_encode_;
    seen_decode_ |= queued.decode.has_value();
    seen_encode_ |= queued.encode.has_value();
    if (!already_mixed && seen_decode_ && seen_encode_) {
        try {
            encode_worker_ = std::thread(&Display::process, this, true);
            split_workers_ = true;
        } catch (const std::bad_alloc &) {
            // The queued job still belongs to the serial worker.
        } catch (const std::system_error &) {
            // Thread creation is optional for a mixed display.
        }
    }
    ready_.notify_all();
    return VA_STATUS_SUCCESS;
}

VAStatus Display::enqueue(Picture &picture)
{
    if (picture.transform.padding && (picture.source->prime_shared() || picture.destination->prime_shared()))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    return queue({picture.source, picture.destination, std::nullopt, picture.source_region,
                  std::nullopt, picture.transform});
}

VAStatus Display::enqueue_encode(Picture &picture)
{
    const auto &input = *picture.h264_encode;
    const auto &seq = input.sequence ? input.sequence : picture.encode_sequence;
    if (!seq || !input.picture)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto coded = buffers.lookup(input.picture->coded_buf);
    if (!coded || coded->type != VAEncCodedBufferType ||
        coded->owner.lock().get() != &picture)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (coded->queued || coded->maps || coded->coded_waiters)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    auto reconstructed = surfaces.lookup(input.picture->CurrPic.picture_id);
    auto &session = *picture.encode;
    auto parameters = input.finish(*seq, picture.profile, session.coded_width, session.coded_height,
                                   picture.encode_frame_rate, picture.packed_headers, picture.encode_headers);
    const bool reordered = parameters.display_order.has_value();
#ifndef TEGRA_EXPERIMENTAL_H264_B
    if (reordered)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
#endif
    const bool bidirectional = input.slice->slice_type % 5 == 1;
    const auto poc = parameters.display_order.value_or(2U * input.picture->frame_num);
    const auto &rate = input.rate_control ? input.rate_control : picture.encode_rate;
    const auto &hrd = input.hrd ? input.hrd : picture.encode_hrd;
    if (session.rc_mode == VA_RC_CBR || session.rc_mode == VA_RC_VBR) {
        VAEncMiscParameterRateControl fallback{};
        fallback.bits_per_second = seq->bits_per_second;
        fallback.target_percentage = 100;
        parameters.rate = h264_rate_control(session.rc_mode, *seq, parameters.headers,
                                           rate ? *rate : fallback, hrd);
        parameters.reset_rate = input.rate_control && input.rate_control->rc_flags.bits.reset;
        parameters.headers.packed_nal_hrd = H264Hrd{parameters.rate->peak_bps, parameters.rate->buffer_bits};
    } else if (seq->vui_parameters_present_flag && seq->vui_fields.bits.low_delay_hrd_flag) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const auto &source_layout = picture.destination->layout;
    const auto &source_format = picture.destination->format;
    if (!reconstructed || reconstructed == picture.destination ||
        reconstructed->format != source_format ||
        reconstructed->layout.width != session.coded_width ||
        reconstructed->layout.height != session.coded_height ||
        source_layout.width < parameters.headers.width || source_layout.height < parameters.headers.height ||
        source_layout.width > session.coded_width || source_layout.height > session.coded_height)
        return VA_STATUS_ERROR_INVALID_SURFACE;

    std::shared_ptr<Surface> reference, past_anchor;
    if (!input.picture->pic_fields.bits.idr_pic_flag) {
        const auto &latest = input.picture->ReferenceFrames[unsigned(bidirectional)];
        reference = surfaces.lookup(latest.picture_id);
        const auto valid_anchor = [&](const auto &surface, const auto &scheduled, std::uint64_t epoch) {
            return surface && surface != reconstructed && surface != picture.destination &&
                surface->format == source_format && surface == scheduled.lock() &&
                surface->write_epoch == epoch &&
                (surface->pending || surface->completed_status() == VA_STATUS_SUCCESS);
        };
        if (!valid_anchor(reference, session.scheduled_reference, session.reference_epoch))
            return VA_STATUS_ERROR_INVALID_SURFACE;
        if (bidirectional) {
            const auto &past = input.picture->ReferenceFrames[0];
            past_anchor = surfaces.lookup(past.picture_id);
            if (past_anchor == reference || !valid_anchor(past_anchor, session.scheduled_past_anchor,
                                                           session.past_anchor_epoch))
                return VA_STATUS_ERROR_INVALID_SURFACE;
            if (past.TopFieldOrderCnt != int(session.past_anchor_poc) ||
                poc <= session.last_b_poc)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if (input.picture->frame_num != session.frame_num + 1 ||
            latest.TopFieldOrderCnt != int(session.anchor_poc) ||
            (reordered && !bidirectional && (poc <= session.anchor_poc || poc - session.anchor_poc > seq->ip_period)))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    auto effective = h264_headers(parameters.headers, parameters.packed);
    if (reference && effective != picture.encode_header_bytes)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    auto headers = parameters.packed;
    const auto result = queue({picture.destination, reconstructed, std::nullopt, std::nullopt,
                               Encode{picture.encode, coded, std::move(parameters), reference, past_anchor}});
    if (result == VA_STATUS_SUCCESS) {
        picture.encode_sequence = seq;
        picture.encode_rate = rate;
        picture.encode_hrd = hrd;
        picture.encode_headers = std::move(headers);
        picture.encode_header_bytes = std::move(effective);
        if (input.frame_rate)
            picture.encode_frame_rate = input.frame_rate;
        if (bidirectional) {
            session.last_b_poc = poc;
        } else {
            session.scheduled_past_anchor = reordered ? reference : nullptr;
            session.past_anchor_epoch = session.reference_epoch;
            session.past_anchor_poc = session.anchor_poc;
            session.scheduled_reference = reconstructed;
            session.reference_epoch = reconstructed->write_epoch;
            session.frame_num = input.picture->frame_num;
            session.anchor_poc = poc;
            session.last_b_poc = 0;
        }
    }
    return result;
}

VAStatus Display::enqueue_hevc_encode(Picture &picture)
{
    const auto &input = *picture.hevc_encode;
    const auto &sequence = input.sequence ? input.sequence : picture.hevc_encode_sequence;
    if (!sequence || !input.picture)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto coded = buffers.lookup(input.picture->coded_buf);
    if (!coded || coded->type != VAEncCodedBufferType || coded->owner.lock().get() != &picture)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (coded->queued || coded->maps || coded->coded_waiters)
        return VA_STATUS_ERROR_SURFACE_BUSY;

    const auto &source = *picture.destination;
    auto reconstructed = surfaces.lookup(input.picture->decoded_curr_pic.picture_id);
    auto &session = *picture.encode;
    const auto frame_rate = input.frame_rate.value_or(picture.encode_frame_rate.value_or(0));
    auto parameters = input.finish(*sequence, source.hevc_format(), source.layout.width,
                                   source.layout.height, frame_rate);
    const auto &previous_sequence = picture.hevc_encode_sequence;
    if (parameters.poc &&
        (!previous_sequence || parameters.coding != picture.hevc_encode_coding ||
         (input.sequence && (!(parameters.vui == hevc_encode_vui(*previous_sequence)) ||
                            (hevc_sps_reference_mode(parameters.coding) &&
                             parameters.intra_period != previous_sequence->intra_period)))))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if ((parameters.coding == NvencHevcCoding::cu16_vbr && session.rc_mode != VA_RC_VBR) ||
        (hevc_sps_reference_mode(parameters.coding) && session.rc_mode != VA_RC_CQP))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
#ifndef TEGRA_EXPERIMENTAL_HEVC_B
    if (parameters.order)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
#endif
    const bool bidirectional = input.slice->slice_type == 0;
    const auto &rate = input.rate_control ? input.rate_control : picture.encode_rate;
    const auto &hrd = input.hrd ? input.hrd : picture.encode_hrd;
    parameters.frame_rate = frame_rate;
    if (session.rc_mode == VA_RC_CBR || session.rc_mode == VA_RC_VBR) {
        VAEncMiscParameterRateControl fallback{};
        fallback.bits_per_second = sequence->bits_per_second;
        fallback.target_percentage = 100;
        parameters.rate = hevc_rate_control(session.rc_mode, *sequence, frame_rate, rate ? *rate : fallback, hrd);
        parameters.reset_rate = input.rate_control && input.rate_control->rc_flags.bits.reset;
    }
    const auto align32 = [](unsigned extent) { return (extent + 31) & ~31U; };
    if (picture.packed_headers & VA_ENC_PACKED_HEADER_SEQUENCE) {
        const auto &headers = input.client_headers ? input.client_headers : picture.hevc_client_headers;
        if (!headers || parameters.coding != NvencHevcCoding::cu16_cqp || source.full_chroma() ||
            headers->level != parameters.level || headers->depth != (source.hevc_format() == NvencHevcFormat{Pixel420::p010} ? 10U : 8U) ||
            headers->width != align32(parameters.width) || headers->height != align32(parameters.height) ||
            headers->visible_width != parameters.width || headers->visible_height != parameters.height ||
            headers->initial_qp != input.picture->pic_init_qp ||
            (parameters.poc && (!picture.hevc_client_headers || headers->annex_b != picture.hevc_client_headers->annex_b)))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        parameters.client_headers = headers;
    }
    if (!reconstructed || reconstructed == picture.destination || reconstructed->format != source.format ||
        reconstructed->layout.width < source.layout.width || reconstructed->layout.height < source.layout.height ||
        reconstructed->layout.width > align32(source.layout.width) ||
        reconstructed->layout.height > align32(source.layout.height))
        return VA_STATUS_ERROR_INVALID_SURFACE;
    std::shared_ptr<Surface> reference, past_anchor;
    if (parameters.poc) {
        const auto &latest = input.picture->reference_frames[unsigned(bidirectional)];
        reference = surfaces.lookup(latest.picture_id);
        const auto valid_anchor = [&](const auto &surface, const auto &scheduled, std::uint64_t epoch) {
            return surface && surface != reconstructed && surface != picture.destination &&
                surface->format == source.format && surface == scheduled.lock() &&
                surface->write_epoch == epoch &&
                (surface->pending || surface->completed_status() == VA_STATUS_SUCCESS);
        };
        if (!valid_anchor(reference, session.scheduled_reference, session.reference_epoch))
            return VA_STATUS_ERROR_INVALID_SURFACE;
        if (bidirectional) {
            const auto &past = input.picture->reference_frames[0];
            past_anchor = surfaces.lookup(past.picture_id);
            if (!valid_anchor(past_anchor, session.scheduled_past_anchor, session.past_anchor_epoch))
                return VA_STATUS_ERROR_INVALID_SURFACE;
            if (past.pic_order_cnt != int(session.past_anchor_poc) || parameters.poc <= session.last_b_poc)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
        } else if (parameters.poc <= session.anchor_poc ||
                   parameters.poc - session.anchor_poc > std::max(1U, sequence->ip_period)) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if (latest.pic_order_cnt != int(session.anchor_poc))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const auto result = queue({picture.destination, reconstructed, std::nullopt, std::nullopt,
                               Encode{picture.encode, coded, parameters, reference, past_anchor}});
    if (result == VA_STATUS_SUCCESS) {
        picture.hevc_encode_sequence = sequence;
        picture.hevc_encode_coding = parameters.coding;
        picture.hevc_client_headers = parameters.client_headers;
        picture.encode_rate = rate;
        picture.encode_hrd = hrd;
        if (input.frame_rate)
            picture.encode_frame_rate = input.frame_rate;
        if (bidirectional) {
            session.last_b_poc = parameters.poc;
        } else {
            session.scheduled_past_anchor = parameters.order ? reference : nullptr;
            session.past_anchor_epoch = session.reference_epoch;
            session.past_anchor_poc = session.anchor_poc;
            session.scheduled_reference = reconstructed;
            session.reference_epoch = reconstructed->write_epoch;
            session.anchor_poc = parameters.poc;
            session.last_b_poc = 0;
        }
    }
    return result;
}

VAStatus Display::enqueue_jpeg_decode(Picture &picture)
{
    auto data = picture.jpeg->finish();
    const auto &image = data.image;
    const auto &surface = *picture.destination;
    const bool dims = surface.layout.width == image.width && surface.layout.height == image.height;
    SurfaceFormat format;
    switch (image.sampling) {
    case JpegSampling::gray: format = PixelJpeg::gray; break;
    case JpegSampling::yuv420: format = Pixel420::nv12; break;
    case JpegSampling::yuv422h: format = PixelJpeg::yuv422h; break;
    case JpegSampling::yuv422v: format = PixelJpeg::yuv422v; break;
    case JpegSampling::yuv444: format = Pixel444::nv24; break;
    }
    if (!dims || surface.format != format)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    return queue({{}, picture.destination, Decode{picture.decode, std::move(data), {}}, {}, {}});
}

VAStatus Display::enqueue_jpeg_encode(Picture &picture)
{
    const auto &input = *picture.jpeg_encode;
    if (!input.picture)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto coded = buffers.lookup(input.picture->coded_buf);
    if (!coded || coded->type != VAEncCodedBufferType || coded->owner.lock().get() != &picture)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (coded->queued || coded->maps || coded->coded_waiters)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    const auto &layout = picture.destination->layout;
    auto parameters = input.finish(layout.width, layout.height, picture.packed_headers != 0);
    // NVJPG is a still-image encoder. Only the source and coded buffer
    // are consumed by hardware; there is no reconstructed video surface.
    return queue({picture.destination, {}, std::nullopt, std::nullopt,
                  Encode{picture.encode, coded, std::move(parameters), {}}});
}

VAStatus Display::enqueue_vp9_encode(Picture &picture)
{
    const auto &input = *picture.vp9_encode;
    const auto &sequence = input.sequence ? input.sequence : picture.vp9_encode_sequence;
    if (!sequence || !input.picture)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto &p = *input.picture;
    const auto coded = buffers.lookup(p.coded_buf);
    if (!coded || coded->type != VAEncCodedBufferType || coded->owner.lock().get() != &picture)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (coded->queued || coded->maps || coded->coded_waiters)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    auto &session = *picture.encode;
    const auto parameters = input.finish(*sequence, session.rc_mode, picture.encode_frame_rate,
                                         picture.encode_rate, picture.encode_hrd);
    const auto &source = *picture.destination;
    auto reconstructed = surfaces.lookup(p.reconstructed_frame);
    const auto align64 = [](unsigned size) { return (size + 63) & ~63U; };
    if (source.layout.width != parameters.width || source.layout.height != parameters.height ||
        !reconstructed || reconstructed == picture.destination || reconstructed->format != source.format ||
        reconstructed->layout.width < parameters.width || reconstructed->layout.height < parameters.height ||
        reconstructed->layout.width > align64(parameters.width) ||
        reconstructed->layout.height > align64(parameters.height))
        return VA_STATUS_ERROR_INVALID_SURFACE;

    std::shared_ptr<Surface> reference;
    if (!parameters.key) {
        reference = surfaces.lookup(p.reference_frames[0]);
        if (!reference || reference == reconstructed || reference == picture.destination ||
            reference != session.scheduled_reference.lock() || reference->write_epoch != session.reference_epoch ||
            (!reference->pending && reference->completed_status() != VA_STATUS_SUCCESS))
            return VA_STATUS_ERROR_INVALID_SURFACE;
        if (session.frame_num >= 255)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const auto result = queue({picture.destination, reconstructed, std::nullopt, std::nullopt,
                               Encode{picture.encode, coded, parameters, reference}});
    if (result == VA_STATUS_SUCCESS) {
        picture.vp9_encode_sequence = sequence;
        if (input.frame_rate)
            picture.encode_frame_rate = input.frame_rate;
        if (input.rate_control)
            picture.encode_rate = input.rate_control;
        if (input.hrd)
            picture.encode_hrd = input.hrd;
        session.scheduled_reference = reconstructed;
        session.reference_epoch = reconstructed->write_epoch;
        session.frame_num = parameters.key ? 0 : session.frame_num + 1;
    }
    return result;
}

VAStatus Display::retain_decode_references(Picture &picture)
{
    if (picture.jpeg)
        return VA_STATUS_SUCCESS;
    std::vector<VASurfaceID> ids;
    if (picture.h264) {
        for (const auto &ref : picture.h264->references()) {
            if (ref.picture_id == picture.destination_id) {
                const auto &pending = picture.field;
                if (!pending || pending->destination != picture.destination ||
                    !std::holds_alternative<H264DecodeData>(pending->data))
                    return VA_STATUS_ERROR_INVALID_SURFACE;
                continue;
            }
            if (std::find(ids.begin(), ids.end(), ref.picture_id) != ids.end())
                return VA_STATUS_ERROR_INVALID_SURFACE;
            ids.push_back(ref.picture_id);
        }
    } else if (picture.vp8 || picture.vp9) {
        const bool inter = picture.vp8 ? picture.vp8->parameters->pic_fields.bits.key_frame
            : picture.vp9->parameters->pic_fields.bits.frame_type &&
              !picture.vp9->parameters->pic_fields.bits.intra_only;
        if (inter)
            for (const auto id : picture.vp8 ? picture.vp8->references() : picture.vp9->references()) {
                if (id == VA_INVALID_SURFACE)
                    return VA_STATUS_ERROR_INVALID_SURFACE;
                if (std::find(ids.begin(), ids.end(), id) == ids.end())
                    ids.push_back(id);
            }
    } else if (picture.mpeg2 || picture.mpeg4 || picture.vc1) {
        // In an I/P pair, the second field predicts from the destination's
        // first field. Some clients still supply an unrelated forward ID.
        const auto &first = picture.field;
        const auto *previous = first ? std::get_if<Mpeg2DecodeData>(&first->data) : nullptr;
        if (picture.mpeg2 && picture.mpeg2->is_second_p_field() && previous &&
            first->destination == picture.destination && previous->picture.type == 1)
            return VA_STATUS_SUCCESS;
        const auto *vc1_first = first ? std::get_if<Vc1DecodeData>(&first->data) : nullptr;
        if (picture.vc1 && picture.vc1->is_second_p_field() && vc1_first &&
            first->destination == picture.destination && vc1_first->picture.type == 1)
            return VA_STATUS_SUCCESS;
        const auto refs = picture.mpeg2 ? picture.mpeg2->references() :
            picture.mpeg4 ? picture.mpeg4->references() : picture.vc1->references();
        for (const auto id : refs)
            if (id != VA_INVALID_SURFACE && std::find(ids.begin(), ids.end(), id) == ids.end())
                ids.push_back(id);
    } else {
        for (const auto &ref : picture.hevc->parameters->ReferenceFrames) {
            if (ref.picture_id == VA_INVALID_SURFACE || ref.flags & VA_PICTURE_HEVC_INVALID)
                continue;
            constexpr auto active = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE | VA_PICTURE_HEVC_RPS_ST_CURR_AFTER |
                                    VA_PICTURE_HEVC_RPS_LT_CURR;
            const auto surface = surfaces.lookup(ref.picture_id);
            // Stock FFmpeg can allocate placeholder VA surfaces for
            // pre-seek pictures listed in an unused short-term RPS.
            if (!(ref.flags & active) && surface && surface != picture.destination && !surface->scheduled)
                continue;
            ids.push_back(ref.picture_id);
        }
    }
    for (const auto id : ids) {
        auto surface = surfaces.lookup(id);
        if (!surface || surface == picture.destination || !surface->scheduled ||
            (!surface->pending && surface->completed_status() != VA_STATUS_SUCCESS))
            return VA_STATUS_ERROR_INVALID_SURFACE;
        if (picture.vp9 ? !surface->scheduled_vp9 : surface->scheduled_owner.lock() != picture.decode)
            return VA_STATUS_ERROR_INVALID_SURFACE;
        const auto identity = surface->scheduled;
        picture.retained.push_back({std::move(surface), identity, id});
    }
    return VA_STATUS_SUCCESS;
}

VAStatus Display::reserve_field(Picture &picture, decltype(PendingField::data) data)
{
    const auto &destination = picture.destination;
    if (destination->cpu_busy ||
        (destination->awaiting_field() && destination->pending_field.lock() != picture.field))
        return VA_STATUS_ERROR_SURFACE_BUSY;
    picture.field = std::make_shared<PendingField>(
        PendingField{std::move(data), destination, std::move(picture.retained)});
    destination->scheduled = 0;
    destination->scheduled_owner.reset();
    destination->scheduled_vp9.reset();
    ++destination->write_epoch;
    destination->field_incomplete = true;
    destination->pending_field = picture.field;
    ready_.notify_all();
    return VA_STATUS_SUCCESS;
}

VAStatus Display::enqueue_h264(Picture &picture, H264DecodeData data)
{
    const auto &destination = picture.destination;
    if (surfaces.lookup(picture.destination_id) != destination)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    const auto &pending = picture.field;
    if (destination->awaiting_field() && destination->pending_field.lock() != pending)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    if (data.picture.field && !pending)
        return reserve_field(picture, std::move(data));
    if (data.picture.field) {
        auto *first = std::get_if<H264DecodeData>(&pending->data);
        if (!first || pending->destination != destination || first->max_references != data.max_references ||
            first->picture.field == data.picture.field || first->picture.frame_number != data.picture.frame_number)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        for (const auto &old : pending->references) {
            const auto match = std::find_if(picture.retained.begin(), picture.retained.end(),
                [&](const auto &ref) { return ref.surface_id == old.surface_id; });
            if (match == picture.retained.end())
                picture.retained.push_back(old);
            else if (match->surface != old.surface || match->identity != old.identity)
                return VA_STATUS_ERROR_INVALID_SURFACE;
        }
        first->second_field.emplace(std::move(static_cast<H264FieldData &>(data)));
        data = std::move(*first);
    }
    picture.field.reset();
    if (next_picture_id_ == std::numeric_limits<H264Slots::PictureId>::max())
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    for (const auto &ref : picture.retained)
        if (ref.surface->scheduled != ref.identity)
            return VA_STATUS_ERROR_INVALID_SURFACE;
    data.picture.id = ++next_picture_id_;
    Decode decode_job{picture.decode, std::move(data), std::move(picture.retained)};
    return queue({nullptr, picture.destination, std::move(decode_job), std::nullopt, std::nullopt});
}

VAStatus Display::enqueue_hevc(Picture &picture, HevcDecodeData data)
{
    if (picture.decode->hevc_mode == DecodeSession::HevcMode::multiview)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    const auto profile = picture.profile;
    const auto depth = (profile == VAProfileHEVCMain12 || profile == VAProfileHEVCMain444_12) ? 12U :
                       (profile == VAProfileHEVCMain10 || profile == VAProfileHEVCMain444_10) ? 10U : 8U;
    const bool full_chroma = profile == VAProfileHEVCMain444 || profile == VAProfileHEVCMain444_10 ||
                             profile == VAProfileHEVCMain444_12;
    if (data.sequence.depth != depth || data.sequence.chroma_format != (full_chroma ? 3U : 1U) ||
        data.sequence.width != picture.decode->width || data.sequence.height != picture.decode->height)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (next_picture_id_ == std::numeric_limits<H264Slots::PictureId>::max())
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    std::vector<DecodeReference> refs;
    refs.reserve(data.references.size());
    for (const auto &reference : data.references) {
        const auto ref = std::find_if(picture.retained.begin(), picture.retained.end(),
                                      [&](const auto &r) { return r.surface_id == reference.id; });
        if (ref == picture.retained.end() && !reference.active)
            continue;
        if (ref == picture.retained.end() || ref->surface->scheduled != ref->identity)
            return VA_STATUS_ERROR_INVALID_SURFACE;
        refs.push_back(*ref);
        data.picture.references.push_back(ref->identity);
    }
    data.picture.id = ++next_picture_id_;
    Decode job{picture.decode, std::move(data), std::move(refs)};
    const auto status = queue({nullptr, picture.destination, std::move(job), std::nullopt, std::nullopt});
    if (status == VA_STATUS_SUCCESS)
        picture.decode->hevc_mode = DecodeSession::HevcMode::single_layer;
    return status;
}

VAStatus Display::enqueue_hevc_multiview(std::shared_ptr<DecodeSession> session,
                                         const std::array<VASurfaceID, 2> &destinations,
                                         const std::array<std::vector<VASurfaceID>, 2> &references,
                                         HevcMultiviewData data)
{
    if (!session || session->hevc_mode == DecodeSession::HevcMode::single_layer)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (destinations[0] == destinations[1])
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (next_picture_id_ > std::numeric_limits<H264Slots::PictureId>::max() - 2)
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    std::array<std::shared_ptr<Surface>, 2> targets;
    std::vector<DecodeReference> retained;
    for (unsigned layer = 0; layer < 2; ++layer) {
        auto &target = targets[layer];
        target = surfaces.lookup(destinations[layer]);
        if (!target || target->format != SurfaceFormat{Pixel420::p010} || target->prime_shared() ||
            target->layout.width != session->width || target->layout.height != session->height)
            return VA_STATUS_ERROR_INVALID_SURFACE;
        if (target->awaiting_field() || target->cpu_busy)
            return VA_STATUS_ERROR_SURFACE_BUSY;
        auto &picture = data.pictures[layer];
        const auto &sequence = data.sequences[layer];
        if (sequence.depth != 10 || sequence.chroma_format != 1 ||
            sequence.width != session->width || sequence.height != session->height ||
            !picture.references.empty() || references[layer].size() > 16)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        picture.id = next_picture_id_ + layer + 1;
        for (auto id : references[layer]) {
            auto surface = surfaces.lookup(id);
            if (!surface || id == destinations[0] || id == destinations[1] ||
                !surface->scheduled || surface->scheduled_owner.lock() != session)
                return VA_STATUS_ERROR_INVALID_SURFACE;
            picture.references.push_back(surface->scheduled);
            retained.push_back({std::move(surface), picture.references.back(), id});
        }
    }
    Decode decode_job{session, std::move(data), std::move(retained)};
    Job job{nullptr, std::move(targets[0]), std::move(decode_job), std::nullopt, std::nullopt};
    job.second_view = std::move(targets[1]);
    const auto status = queue(std::move(job));
    if (status == VA_STATUS_SUCCESS) {
        next_picture_id_ += 2;
        session->hevc_mode = DecodeSession::HevcMode::multiview;
    }
    return status;
}

template<class Data>
VAStatus Display::enqueue_referenced(Picture &picture, Data data)
{
    if (next_picture_id_ == std::numeric_limits<H264Slots::PictureId>::max())
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    for (const auto &ref : picture.retained)
        if (ref.surface->scheduled != ref.identity ||
            ref.surface->scheduled_owner.lock() != picture.decode)
            return VA_STATUS_ERROR_INVALID_SURFACE;
    data.id = ++next_picture_id_;
    Decode job{picture.decode, std::move(data), std::move(picture.retained)};
    return queue({nullptr, picture.destination, std::move(job), std::nullopt, std::nullopt});
}

VAStatus Display::enqueue_vp9(Picture &picture, Vp9DecodeData data)
{
    const auto pixels = picture.destination->format;
    const auto depth = pixels == SurfaceFormat{Pixel420::p012} ? 12U : pixels == SurfaceFormat{Pixel420::p010} ? 10U : 8U;
    if (data.parameters.bit_depth != depth)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (next_picture_id_ == std::numeric_limits<H264Slots::PictureId>::max())
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    auto stream = picture.decode->vp9;
    for (const auto &ref : picture.retained) {
        const auto &reference_stream = ref.surface->scheduled_vp9;
        if (ref.surface->scheduled != ref.identity || !reference_stream ||
            (stream && stream != reference_stream))
            return VA_STATUS_ERROR_INVALID_SURFACE;
        // A replacement VA context may continue a stream only after its
        // previous context has detached. Queued pictures retain the stream.
        if (const auto owner = reference_stream->context.lock(); owner && owner != picture.decode)
            return VA_STATUS_ERROR_INVALID_SURFACE;
        stream = reference_stream;
    }
    if (!stream)
        stream = std::make_shared<Vp9DecodeStream>();
    data.id = ++next_picture_id_;
    Decode job{picture.decode, std::move(data), std::move(picture.retained), stream};
    const auto result = queue({nullptr, picture.destination, std::move(job), std::nullopt, std::nullopt});
    if (result == VA_STATUS_SUCCESS) {
        stream->context = picture.decode;
        picture.decode->vp9 = std::move(stream);
    }
    return result;
}

VAStatus Display::enqueue_vp8(Picture &picture, Vp8DecodeData data)
{
    return enqueue_referenced(picture, std::move(data));
}

VAStatus Display::enqueue_mpeg2(Picture &picture, Mpeg2DecodeData data)
{
    const auto &destination = picture.destination;
    const auto &first = picture.field;
    if (surfaces.lookup(picture.destination_id) != destination)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (destination->awaiting_field() && destination->pending_field.lock() != first)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    if (data.picture.structure == Mpeg2Structure::frame) {
        picture.field.reset();
        return enqueue_referenced(picture, std::move(data));
    }

    if (data.first_field)
        return reserve_field(picture, std::move(data));

    auto *previous = first ? std::get_if<Mpeg2DecodeData>(&first->data) : nullptr;
    if (!previous || first->destination != destination || previous->picture.structure == data.picture.structure)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto first_type = previous->picture.type;
    const bool intra_pair = first_type == 1 && data.picture.type == 2;
    if (!intra_pair && (first_type != data.picture.type || previous->references != data.references))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (!intra_pair) {
        if (picture.retained.size() != first->references.size())
            return VA_STATUS_ERROR_INVALID_SURFACE;
        for (std::size_t index = 0; index < picture.retained.size(); ++index) {
            const auto &second = picture.retained[index];
            const auto &previous = first->references[index];
            if (second.surface != previous.surface || second.identity != previous.identity)
                return VA_STATUS_ERROR_INVALID_SURFACE;
        }
    }

    auto pair = std::move(*previous);
    pair.second_field.emplace(data.picture, std::move(data.stream));
    picture.retained = std::move(first->references);
    picture.field.reset();
    return enqueue_referenced(picture, std::move(pair));
}

VAStatus Display::enqueue_mpeg4(Picture &picture, Mpeg4DecodeData data)
{
    if (data.picture.interlaced && picture.profile != VAProfileMPEG4AdvancedSimple)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    return enqueue_referenced(picture, std::move(data));
}

VAStatus Display::enqueue_vc1(Picture &picture, Vc1DecodeData data)
{
    const auto &destination = picture.destination;
    const auto &pending = picture.field;
    if (surfaces.lookup(picture.destination_id) != destination)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (destination->awaiting_field() && destination->pending_field.lock() != pending)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    if (data.field == Vc1Field::none) {
        picture.field.reset();
        return enqueue_referenced(picture, std::move(data));
    }
    if (data.field == Vc1Field::first)
        return reserve_field(picture, std::move(data));

    auto *first = pending ? std::get_if<Vc1DecodeData>(&pending->data) : nullptr;
    if (!first || pending->destination != destination || first->top_field_first != data.top_field_first ||
        first->picture.luma_range != data.picture.luma_range || first->picture.chroma_range != data.picture.chroma_range)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto pair_type = (std::to_integer<unsigned>(first->stream[4]) >> 3) & 7;
    const auto first_type = vc1_field_type(pair_type, true);
    const auto second_type = vc1_field_type(pair_type, false);
    if (first->picture.type != first_type || data.picture.type != second_type)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (first_type == second_type) {
        if (picture.retained.size() != pending->references.size() ||
            first->references != data.references)
            return VA_STATUS_ERROR_INVALID_SURFACE;
        for (std::size_t index = 0; index < picture.retained.size(); ++index) {
            const auto &second = picture.retained[index];
            const auto &previous = pending->references[index];
            if (second.surface != previous.surface || second.identity != previous.identity)
                return VA_STATUS_ERROR_INVALID_SURFACE;
        }
    }
    auto pair = std::move(*first);
    pair.second_field = std::move(data.stream);
    // BI is intra-coded but disposable. When paired with B, the B field
    // supplies the prediction anchors even if it was submitted second.
    if (first_type == 4 && second_type == 3) {
        pair.picture.type = second_type;
        pair.references = data.references;
    } else {
        picture.retained = std::move(pending->references);
    }
    picture.field.reset();
    return enqueue_referenced(picture, std::move(pair));
}

TiledSurface Display::decode(const Decode &job, const H264EarlyDetileSelector &select_detile)
{
    const auto resident = [&](VASurfaceID id) -> const TiledSurface & {
        const auto ref = std::find_if(job.refs.begin(), job.refs.end(),
                                      [id](const auto &value) { return value.surface_id == id; });
        if (ref == job.refs.end() || ref->surface->resident != ref->identity || !ref->surface->tiled)
            throw std::invalid_argument("VA reference generation has not decoded");
        return *ref->surface->tiled;
    };
    const auto *mpeg2 = std::get_if<Mpeg2DecodeData>(&job.data);
    const auto *mpeg4 = std::get_if<Mpeg4DecodeData>(&job.data);
    const auto *vc1 = std::get_if<Vc1DecodeData>(&job.data);
    if (mpeg2 || mpeg4 || vc1) {
        auto &session = *job.session;
        const bool intra = mpeg2 ? mpeg2->picture.type == 1 :
            mpeg4 ? mpeg4->picture.type == 0 : vc1->picture.type == 1;
        const bool bi = vc1 && vc1->picture.type == 4;
        if (session.failed && !intra && !bi)
            throw std::invalid_argument("VA MPEG session requires an intra picture after failure");
        const auto &references = mpeg2 ? mpeg2->references : mpeg4 ? mpeg4->references : vc1->references;
        std::array<const Mpeg2Decoded *, 2> anchors{};
        for (unsigned slot = 0; slot < anchors.size(); ++slot) {
            const auto id = references[slot];
            if (id != VA_INVALID_SURFACE) {
                anchors[slot] = resident(id).mpeg2.get();
                if (!anchors[slot])
                    throw std::invalid_argument("VA MPEG reference has no resident backing");
            }
        }
        if (!session.mpeg2)
            session.mpeg2 = std::make_unique<NvdecMpeg2>(device, session.placement);
        const auto decode_picture = [&] {
            if (mpeg4)
                return session.mpeg2->decode(mpeg4->picture, mpeg4->vop.data(), mpeg4->vop.size(),
                                             anchors[0], anchors[1]);
            if (vc1) {
                if (!vc1->second_field.empty())
                    return session.mpeg2->decode_fields(vc1->picture, vc1->stream, vc1->second_field,
                                                        anchors[0], anchors[1]);
                return session.mpeg2->decode(vc1->picture, vc1->stream, anchors[0], anchors[1]);
            }
            if (mpeg2->second_field) {
                const auto &[second, stream] = *mpeg2->second_field;
                return session.mpeg2->decode_fields(mpeg2->picture, mpeg2->stream, second, stream,
                                                    anchors[0], anchors[1]);
            }
            return session.mpeg2->decode(mpeg2->picture, mpeg2->stream, anchors[0], anchors[1]);
        };
        auto output = std::make_shared<Mpeg2Decoded>(decode_picture());
        if (!bi)
            session.failed = false;
        return {nullptr, output->layout, nullptr, nullptr, nullptr, std::move(output)};
    }
    if (const auto *vp8 = std::get_if<Vp8DecodeData>(&job.data)) {
        auto &session = *job.session;
        if (session.failed && !vp8->frame.key)
            throw std::invalid_argument("VA VP8 session requires a key picture after failure");
        std::array<const Vp8Decoded *, 3> inputs{};
        if (!vp8->frame.key)
            for (unsigned slot = 0; slot < inputs.size(); ++slot) {
                inputs[slot] = resident(vp8->references[slot]).vp8.get();
                if (!inputs[slot])
                    throw std::invalid_argument("VA VP8 input is not a VP8 reference backing");
            }
        if (!session.vp8)
            session.vp8 = std::make_unique<NvdecVp8>(device, session.placement);
        auto output = std::make_shared<Vp8Decoded>(session.vp8->decode_coded(vp8->partitions, vp8->frame, inputs));
        session.failed = false;
        return {nullptr, output->layout, nullptr, nullptr, std::move(output)};
    }
    if (const auto *vp9 = std::get_if<Vp9DecodeData>(&job.data)) {
        auto &stream = *job.vp9;
        // A completed failure or an omitted dependency can recover on a
        // key picture. A decoder with unresolved DMA rejects every picture
        // and retains its mappings until the stream is released.
        if (stream.failed && vp9->parameters.pic_fields.bits.frame_type)
            throw std::invalid_argument("VA VP9 session requires a key picture after failure");
        std::array<const Vp9Decoded *, 3> references{};
        for (unsigned slot = 0; slot < references.size(); ++slot) {
            const auto id = vp9->references[slot];
            if (id == VA_INVALID_SURFACE)
                continue;
            references[slot] = resident(id).vp9.get();
            if (!references[slot])
                throw std::invalid_argument("VA VP9 input is not a VP9 reference backing");
        }
        if (!stream.decoder)
            stream.decoder = std::make_unique<NvdecVp9>(device, job.session->placement);
        const auto check_header = [&](const Vp9Frame &frame) { vp9->check_header(frame); };
        auto output = std::make_shared<Vp9Decoded>(stream.decoder->decode_coded(vp9->packet, references, check_header));
        stream.failed = false;
        return {nullptr, output->layout, nullptr, std::move(output)};
    }
    if (const auto *hevc = std::get_if<HevcDecodeData>(&job.data)) {
        for (const auto &ref : job.refs)
            if (ref.surface->resident != ref.identity || !ref.surface->tiled)
                throw std::invalid_argument("HEVC reference backing has not decoded");
        auto &session = *job.session;
        if ((hevc->picture.idr || hevc->picture.cra) && (!session.hevc || session.failed)) {
            session.hevc.reset();
            session.hevc = std::make_unique<NvdecHevc>(device, hevc->sequence.depth,
                                                      hevc->sequence.width, hevc->sequence.height,
                                                      hevc->sequence.chroma_format, session.placement);
            session.failed = false;
        }
        if (!session.hevc || session.failed)
            throw std::invalid_argument("VA HEVC session requires a random-access picture");
        try {
            auto output = session.hevc->decode(hevc->sequence, hevc->picture, hevc->stream);
            TiledSurface tiled{std::move(output.pixels), output.layout};
            tiled.video_444 = output.full_chroma;
            return tiled;
        } catch (...) {
            session.failed = session.hevc->requires_reset();
            throw;
        }
    }
    const auto &data = std::get<H264DecodeData>(job.data);
    const auto prepare_h264 = [&](const H264FieldData &field) {
        H264Picture picture = field.picture;
        picture.id = data.picture.id;
        std::optional<H264Reference> base;
        VASurfaceID base_id = VA_INVALID_SURFACE;
        for (const auto &record : field.references) {
            const auto fields = h264_fields(record.flags);
            H264Reference reference{};
            reference.frame_index = static_cast<std::uint16_t>(record.frame_idx);
            reference.top_order = record.TopFieldOrderCnt;
            reference.bottom_order = record.BottomFieldOrderCnt;
            reference.long_term = (record.flags & VA_PICTURE_H264_LONG_TERM_REFERENCE) != 0;
            reference.fields = fields ? fields : 3;
            if (record.picture_id == data.field_surface) {
                reference.id = picture.id;
                reference.field_coded = true;
            } else {
                const auto &tiled = resident(record.picture_id);
                const auto ref = std::find_if(job.refs.begin(), job.refs.end(),
                    [&](const auto &value) { return value.surface_id == record.picture_id; });
                reference.id = ref->identity;
                reference.pixels = tiled.pixels;
                reference.field_coded = tiled.h264_field_pair || reference.fields != 3;
                if (picture.mvc) {
                    if (!tiled.h264_view)
                        throw std::invalid_argument("VA MVC reference has no view");
                    if (*tiled.h264_view != picture.mvc->view_id) {
                        if (base || *tiled.h264_view != 0 || reference.top_order != picture.top_order ||
                            reference.bottom_order != picture.bottom_order)
                            throw std::invalid_argument("invalid VA MVC inter-view surface");
                        base_id = record.picture_id;
                        base = reference;
                        continue;
                    }
                }
            }
            picture.refs.push_back(std::move(reference));
        }
        if (base) {
            for (unsigned list = 0; list < 2; ++list) {
                const auto &surfaces = data.mvc_slice_lists[list];
                if (std::find(surfaces.begin(), surfaces.end(), base_id) != surfaces.end()) {
                    if (picture.refs.size() >= H264Slots::reference_count)
                        throw std::invalid_argument("VA MVC aliases exceed the firmware DPB");
                    picture.mvc->inter_view[list].push_back(picture.refs.size());
                    picture.refs.push_back(*base);
                }
            }
        }
        return picture;
    };
    const auto picture = prepare_h264(data);
    auto &session = *job.session;
    try {
        if (picture.idr && (session.failed || !session.decoder ||
                            session.max_references != data.max_references ||
                            session.h264_frame_mbs_only != picture.controls.frame_mbs_only)) {
            session.decoder.reset();
            session.decoder = std::make_unique<NvdecH264>(device, data.max_references,
                                                         session.width, session.height,
                                                         picture.controls.frame_mbs_only, picture.mvc.has_value(), session.placement);
            session.max_references = data.max_references;
            session.h264_frame_mbs_only = picture.controls.frame_mbs_only;
            session.failed = false;
        }
        if (session.failed || !session.decoder)
            throw std::invalid_argument("VA H.264 session requires an IDR");
        auto output = data.second_field
            ? session.decoder->decode_fields(data.stream, picture, data.second_field->stream,
                                             prepare_h264(*data.second_field))
            : session.decoder->decode(data.stream, picture, {}, {},
                                      picture.controls.frame_mbs_only && !picture.mvc
                                          ? select_detile : H264EarlyDetileSelector{});
        TiledSurface tiled{std::move(output.pixels), output.layout};
        tiled.h264_field_pair = data.second_field.has_value();
        tiled.h264_progressive = picture.controls.frame_mbs_only && !picture.mvc;
        if (picture.mvc)
            tiled.h264_view = picture.mvc->view_id;
        return tiled;
    } catch (...) {
        // Pre-submit failures leave the decoder's committed references intact.
        // An unresolved submission may have written its destination scratch slot.
        session.failed = !session.decoder || session.decoder->requires_reset();
        throw;
    }
}

namespace {
template<class Predicate>
bool wait_until(std::condition_variable &ready, std::unique_lock<std::mutex> &lock,
                std::uint64_t timeout_ns, Predicate finished)
{
    if (timeout_ns == VA_TIMEOUT_INFINITE) {
        ready.wait(lock, finished);
        return true;
    }
    constexpr auto chunk = std::chrono::hours(24);
    constexpr auto chunk_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(chunk).count());
    while (timeout_ns > chunk_ns) {
        if (ready.wait_for(lock, chunk, finished))
            return true;
        timeout_ns -= chunk_ns;
    }
    return ready.wait_for(lock, std::chrono::nanoseconds(timeout_ns), finished);
}
}

VAStatus Display::wait_coded(Buffer &buffer, std::unique_lock<std::mutex> &lock,
                             std::uint64_t timeout_ns)
{
    ++buffer.coded_waiters;
    const bool completed = wait_until(ready_, lock, timeout_ns, [&] { return !buffer.queued; });
    --buffer.coded_waiters;
    return completed ? buffer.coded_result : VA_STATUS_ERROR_TIMEDOUT;
}

VAStatus Display::wait(Surface &surface, std::unique_lock<std::mutex> &lock,
                       std::uint64_t timeout_ns)
{
    if (!wait_until(ready_, lock, timeout_ns, [&] {
        return surface.awaiting_field() || (surface.pending == 0 && !surface.cpu_busy);
    }))
        return VA_STATUS_ERROR_TIMEDOUT;
    return surface.completed_status();
}

std::optional<TiledSurface> Display::prepare_vpp_encoder_input(const Job &job)
{
    const auto &source = *job.source;
    const auto &target = *job.destination;
    if (!target.prefer_tiled_vpp_output() || target.prime_shared() ||
        target.format != SurfaceFormat{Pixel420::nv12} || job.transform || job.transform.color ||
        job.transform.padding ||
        !source.tiled || !source.tiled->h264_progressive || source.backing ||
        !NvencH264::valid_extent(target.layout.width, target.layout.height))
        return std::nullopt;
    const auto layout = NvencH264::input_layout(target.layout.width, target.layout.height);
    if (!NvencH264::can_retile_nv12(layout, layout))
        return std::nullopt;

    auto pixels = target.tiled && target.tiled->h264_prepared && !target.poisoned()
        ? target.tiled->pixels : NvencH264::allocate_prepared_input(device, layout);
    const auto region = job.source_region.value_or(
        VicRect{0, 0, source.layout.width - 1, source.layout.height - 1});
    vic_.blit_tiled_nv12(source.tiled->pixels, source.tiled->layout, pixels, layout, region);
    TiledSurface output{std::move(pixels), layout};
    output.h264_prepared = true;
    return output;
}

NvencNextInput Display::next_nvenc_input(const Job &job)
{
    std::lock_guard guard(mutex);
    // Speculative tiling reserves a future input outside the active job.
    // A mixed display already overlaps whole jobs with tracked surfaces.
    if (stopping_ || jobs_.empty() || split_workers_)
        return {};
    auto &next = jobs_.front();
    if (!next.encode || next.encode->session != job.encode->session ||
        !next.encode->reference || next.encode->past_anchor || !next.source ||
        next.source == job.destination || next.encode->parameters.index() != job.encode->parameters.index())
        return {};
    const auto &s = *next.source;
    if (s.format != job.source->format || s.prime_shared() || s.native_layout || s.split || s.cpu_busy ||
        !s.backing || s.tiled || s.backing_status() != VA_STATUS_SUCCESS)
        return {};
    auto layout = s.layout;
    const auto &params = next.encode->parameters;
    if (auto *p = std::get_if<HevcEncodeParameters>(&params)) {
        const auto &current = std::get<HevcEncodeParameters>(job.encode->parameters);
        const auto coded = s.private_hevc_encode_layout();
        if (p->order || p->width != current.width ||
            p->height != current.height || p->level != current.level || p->coding != current.coding ||
            layout.width != p->width || layout.height != p->height)
            return {};
        if (coded && s.hevc_edges_ready) {
            layout = *coded;
        } else {
            const auto expected = NvencHevc::source_layout_420(p->width, p->height, std::get<Pixel420>(s.format));
            if (layout.width != expected.width || layout.height != expected.height ||
                layout.stride != expected.stride || layout.luma_offset || layout.uv_offset() != expected.uv_offset())
                return {};
        }
    } else if (auto *p = std::get_if<NvencIdrParameters>(&params)) {
        const auto &current = std::get<NvencIdrParameters>(job.encode->parameters);
        if (p->display_order || p->headers.lossless_444() || p->headers.width != current.headers.width ||
            p->headers.height != current.headers.height || layout.width != p->headers.width ||
            layout.height != p->headers.height)
            return {};
    } else if (auto *p = std::get_if<Vp9EncodeParameters>(&params)) {
        const auto &current = std::get<Vp9EncodeParameters>(job.encode->parameters);
        if (p->key || current.width != p->width || current.height != p->height ||
            layout.width != p->width || layout.height != p->height)
            return {};
    } else {
        return {};
    }
    if (s.backing->size() < layout.size())
        return {};
    return {s.backing, &next.nvenc_input, layout};
}

bool Display::can_overlap(const Job &encode, const Job &other)
{
    // The original worker can still be finishing an encode when the second
    // worker starts. Keep encoder jobs ordered within the display.
    if (!encode.encode || other.encode)
        return false;
    // Private codec surfaces can only intersect here through a VA surface.
    // PRIME and native modifier surfaces keep their established serial order.
    const std::array encoded{encode.source.get(), encode.destination.get(),
                             encode.encode->reference.get(), encode.encode->past_anchor.get()};
    for (const auto *s : encoded)
        if (s && s->prime_shared())
            return false;
    const auto independent = [&](const auto &s) {
        return !s || (!s->prime_shared() && std::find(encoded.begin(), encoded.end(), s.get()) == encoded.end());
    };
    return independent(other.source) && independent(other.destination) && independent(other.second_view) &&
        (!other.decode || std::all_of(other.decode->refs.begin(), other.decode->refs.end(),
                                      [&](const auto &ref) { return independent(ref.surface); }));
}

void Display::process(bool encode_worker)
{
    std::unique_lock lock(mutex);
    for (;;) {
        ready_.wait(lock, [&] {
            if (jobs_.empty())
                return stopping_;
            const auto &job = jobs_.front();
            if (split_workers_ && bool(job.encode) != encode_worker)
                return false;
            const auto *other = encode_worker ? active_media_ : active_encode_;
            if (other && !(encode_worker ? can_overlap(job, *other) : can_overlap(*other, job)))
                return false;
            if ((job.destination && job.destination->cpu_busy) || (job.source && job.source->cpu_busy) ||
                (job.second_view && job.second_view->cpu_busy))
                return false;
            if (job.encode && ((job.encode->reference && job.encode->reference->cpu_busy) ||
                               (job.encode->past_anchor && job.encode->past_anchor->cpu_busy)))
                return false;
            return !job.decode || std::none_of(job.decode->refs.begin(), job.decode->refs.end(),
                [](const DecodeReference &ref) { return ref.surface->cpu_busy; });
        });
        if (jobs_.empty())
            return;
        auto job = std::move(jobs_.front());
        jobs_.pop_front();
        auto &active = encode_worker ? active_encode_ : active_media_;
        active = &job;
        if (split_workers_)
            ready_.notify_all();
        VAStatus result = job.early_vpp_status;
        const auto check_source = [&](const Surface &surface) {
            if (result == VA_STATUS_SUCCESS)
                // Any field reservation was made after this read was admitted.
                // The earlier job still reads the previous completed contents.
                result = surface.backing_status();
        };
        if (job.source)
            check_source(*job.source);
        if (job.decode)
            for (const auto &ref : job.decode->refs)
                check_source(*ref.surface);
        if (job.encode && job.encode->reference)
            check_source(*job.encode->reference);
        if (job.encode && job.encode->past_anchor)
            check_source(*job.encode->past_anchor);
        const bool project = job.destination && job.destination->prime_shared() && (job.decode || job.encode);
        if (project && job.destination->poisoned())
            result = job.decode ? VA_STATUS_ERROR_DECODING_ERROR : VA_STATUS_ERROR_ENCODING_ERROR;
        lock.unlock();
        std::optional<TiledSurface> tiled, second_tiled;
        std::vector<std::byte> packet;
        unsigned average_qp = 0;
        std::shared_ptr<GemBuffer> output;
        std::optional<BlockLinear420> published_native;
        Job *early_vpp_job = nullptr;
        std::shared_ptr<GemBuffer> early_vpp_output;
        std::exception_ptr early_vpp_error;
        if (result == VA_STATUS_SUCCESS) {
            const auto failed = job.decode ? VA_STATUS_ERROR_DECODING_ERROR :
                job.encode ? VA_STATUS_ERROR_ENCODING_ERROR : VA_STATUS_ERROR_OPERATION_FAILED;
            try {
                if (job.nvenc_input.failure)
                    std::rethrow_exception(job.nvenc_input.failure);
                NvencInputPipeline pipeline{job.nvenc_input.ready, [&] { return next_nvenc_input(job); }};
                if (job.second_view) {
                    auto &decode_job = *job.decode;
                    auto &session = *decode_job.session;
                    const auto &pair = std::get<HevcMultiviewData>(decode_job.data);
                    for (const auto &ref : decode_job.refs)
                        if (ref.surface->resident != ref.identity)
                            throw std::invalid_argument("HEVC multiview reference generation was replaced");
                    if (pair.pictures[0].idr) {
                        session.hevc.reset();
                        session.hevc = std::make_unique<NvdecHevc>(device, 10, session.width, session.height, 1, session.placement);
                        session.failed = false;
                    }
                    if (session.failed || !session.hevc)
                        throw std::invalid_argument("HEVC multiview context requires an IDR");
                    auto base = session.hevc->decode_multiview_base(pair.sequences, pair.streams, pair.enhancement,
                                                                   pair.max_one_active_ref_layer, pair.pictures);
                    auto dependent = session.hevc->decode_multiview_dependent();
                    tiled.emplace(TiledSurface{std::move(base.pixels), base.layout});
                    second_tiled.emplace(TiledSurface{std::move(dependent.pixels), dependent.layout});
                } else if (job.decode && std::holds_alternative<JpegDecodeData>(job.decode->data)) {
                    auto &jpeg = std::get<JpegDecodeData>(job.decode->data);
                    auto &session = *job.decode->session;
                    merge_jpeg_decode_tables(jpeg.image, session.jpeg_tables ? *session.jpeg_tables : jpeg_default_decode_tables());
                    NvjpgDecoder decoder(device);
                    const bool nv12 = !project && jpeg.image.sampling == JpegSampling::yuv420 &&
                        jpeg.image.height % 16 == 0;
                    auto decoded = decoder.decode(jpeg.packet, jpeg.image, nv12 ? job.destination->layout.uv_offset() : 0);
                    if (decoded.nv12) {
                        output = std::move(decoded.nv12);
                    } else if (jpeg.image.sampling == JpegSampling::yuv420) {
                        const auto layout = job.destination->layout;
                        output = project && !job.destination->split && !job.destination->native_layout
                            ? job.destination->backing : allocate(layout);
                        jpeg_to_semiplanar(decoded, output, layout.stride, layout.stride,
                                           layout.uv_offset(), layout.luma_offset);
                    } else {
                        tiled.emplace();
                        tiled->jpeg = std::make_shared<NvjpgDecoded>(std::move(decoded));
                    }
                    session.jpeg_tables = std::move(jpeg.image.tables);
                } else if (job.decode) {
                    H264EarlyDetileSelector select_detile;
#ifdef DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT
                    if (!project && std::holds_alternative<H264DecodeData>(job.decode->data)) {
                        select_detile = [&]() -> std::optional<H264EarlyDetile> {
                            Nv12Layout layout{};
                            std::optional<VicRect> region;
                            {
                                std::lock_guard guard(mutex);
                                if (jobs_.empty())
                                    return std::nullopt;
                                auto &next = jobs_.front();
                                if (active_encode_ && !can_overlap(*active_encode_, next))
                                    return std::nullopt;
                                if (next.source != job.destination || !next.destination ||
                                    next.destination == job.destination || next.decode || next.encode ||
                                    next.transform || next.transform.color || next.transform.padding ||
                                    next.destination->prime_shared() || next.destination->cpu_busy ||
                                    next.destination->prefer_tiled_vpp_output() ||
                                    next.destination->format != SurfaceFormat{Pixel420::nv12})
                                    return std::nullopt;
                                layout = next.destination->layout;
                                if (next.destination->backing && !next.destination->backing->poisoned())
                                    early_vpp_output = next.destination->backing;
                                region = next.source_region.value_or(VicRect{
                                    0, 0, job.destination->layout.width - 1, job.destination->layout.height - 1});
                                // Only the media worker pops VPP jobs. Appends preserve deque references.
                                early_vpp_job = &next;
                            }
                            try {
                                if (!early_vpp_output)
                                    early_vpp_output = allocate(layout);
                            } catch (const std::bad_alloc &) {
                                return std::nullopt;
                            } catch (const std::system_error &) {
                                return std::nullopt;
                            }
                            return H264EarlyDetile{vic_, early_vpp_output, layout, nullptr, region, &early_vpp_error};
                        };
                    }
#endif
                    tiled = decode(*job.decode, select_detile);
                } else if (job.encode &&
                           std::holds_alternative<JpegEncodeParameters>(job.encode->parameters)) {
                    auto &params = std::get<JpegEncodeParameters>(job.encode->parameters);
                    const auto &source = *job.source;
                    NvjpgEncoder encoder(device);
                    packet = encoder.encode(linear_pixels(source), source.layout, params.quant,
                                            std::move(params.header), !job.source->prime_shared());
                } else if (job.encode &&
                           std::holds_alternative<Vp9EncodeParameters>(job.encode->parameters)) {
                    const auto &encoded = *job.encode;
                    auto &session = *encoded.session;
                    const auto &params = std::get<Vp9EncodeParameters>(encoded.parameters);
                    if (!session.vp9_encoder)
                        session.vp9_encoder = std::make_unique<NvencVp9>(device, session.placement);
                    if (!params.key && (session.needs_idr || !encoded.reference || !encoded.reference->tiled ||
                        encoded.reference->tiled->pixels != session.vp9_encode_reference.lock()))
                        throw std::invalid_argument("VP9 encode session requires the previous reconstruction");
                    const auto &source = *job.source;
                    auto linear = linear_pixels(source);
                    Vp9RateControl::Picture controls{params.qindex, params.filter};
                    if (params.rate) {
                        if (!session.vp9_rate_control || session.needs_idr || params.reset_rate ||
                            !session.vp9_rate_control->matches(params.width, params.height, *params.rate))
                            session.vp9_rate_control = std::make_unique<Vp9RateControl>(params.width, params.height,
                                                                                       *params.rate);
                        controls = session.vp9_rate_control->start_picture(params.key);
                    }
                    auto output = params.key
                        ? session.vp9_encoder->encode_keyframe(vic_, linear, source.layout, controls.filter, controls.qindex, params.sharpness)
                        : session.vp9_encoder->encode_inter(vic_, linear, source.layout, controls.filter, controls.qindex, params.sharpness, &pipeline);
                    packet = std::move(output.packet);
                    average_qp = controls.qindex;
                    if (params.rate)
                        session.vp9_rate_control->finish_picture(params.key, packet.size());
                    session.vp9_encode_reference = output.luma;
                    tiled = TiledSurface{std::move(output.luma), output.layout};
                    tiled->vp9_encode_chroma = std::move(output.chroma);
                } else if (job.encode &&
                           std::holds_alternative<HevcEncodeParameters>(job.encode->parameters)) {
                    const auto &encoded = *job.encode;
                    auto &session = *encoded.session;
                    const auto &params = std::get<HevcEncodeParameters>(encoded.parameters);
                    const auto &source = *job.source;
                    const bool refresh = !session.hevc_encoder || session.needs_idr ||
                        params.width != session.encoder_width || params.height != session.encoder_height ||
                        params.level != session.hevc_level || params.coding != session.hevc_coding ||
                        (hevc_sps_reference_mode(params.coding) && params.intra_period != session.hevc_intra_period);
                    if (refresh && encoded.reference)
                        throw std::invalid_argument("HEVC encode session requires an IDR");
                    if (refresh) {
                        session.encode_upload.reset();
                        session.hevc_encoder.reset();
                        session.hevc_encoder = std::make_unique<NvencHevc>(
                            device, params.width, params.height, source.hevc_format(), params.level,
                            std::nullopt, params.coding, params.intra_period, session.placement);
                        session.encoder_width = params.width;
                        session.encoder_height = params.height;
                        session.hevc_level = params.level;
                        session.hevc_coding = params.coding;
                        session.hevc_intra_period = params.intra_period;
                    }
                    const auto matches = [](const auto &surface, const auto &anchor) {
                        return surface->tiled && surface->tiled->hevc_reconstruction &&
                            surface->tiled->hevc_reconstruction == anchor.lock();
                    };
                    if ((encoded.reference && !matches(encoded.reference, session.hevc_reference)) ||
                        (encoded.past_anchor && !matches(encoded.past_anchor, session.hevc_past_reference)))
                        throw std::invalid_argument("HEVC encode reference does not match the retained anchor");
                    auto &encoder = *session.hevc_encoder;
                    auto linear = source.full_chroma()
                        ? pad_444_source(source, encoder.source_layout_444(), session.encode_upload)
                        : pad_hevc_source(source, encoder.source_layout(), session.encode_upload);
                    auto picture = encoded.past_anchor
                        ? encoder.encode_b(vic_, linear, params.qp, *params.order, params.rate, params.reset_rate, params.prefix)
                        : encoded.reference
                            ? encoder.encode_p(vic_, linear, params.qp, params.rate, params.reset_rate, params.order,
                                               params.prefix, params.client_headers.get(),
                                               !source.full_chroma() && !params.order ? &pipeline : nullptr)
                            : encoder.encode_idr(vic_, linear, params.qp, params.rate, params.reset_rate,
                                                 params.frame_rate, params.order, params.vui, params.prefix, params.client_headers.get());
                    packet = std::move(picture.packet);
                    average_qp = picture.average_qp;
                    if (!encoded.past_anchor) {
                        session.hevc_past_reference = params.order && encoded.reference
                            ? session.hevc_reference : std::weak_ptr<const NvencHevcSurface>{};
                        session.hevc_reference = picture.reconstruction;
                    }
                    const auto layout = source.full_chroma() ? BlockLinear420{} : picture.reconstruction->layout();
                    tiled = TiledSurface{nullptr, layout, std::move(picture.reconstruction)};
                } else if (job.encode) {
                    auto &encoded = *job.encode;
                    const auto &parameters = std::get<NvencIdrParameters>(encoded.parameters);
                    auto &encoder = encoded.session->encoder;
                    if (encoded.session->needs_idr && encoded.reference)
                        throw std::runtime_error("H.264 encoder requires a new IDR after a failed picture");
                    const auto &headers = parameters.headers;
                    const bool new_size = headers.width != encoded.session->encoder_width ||
                                          headers.height != encoded.session->encoder_height;
                    if (new_size && encoded.reference)
                        throw std::invalid_argument("the H.264 visible dimensions changed within a GOP");
                    if (!encoder || encoded.session->needs_idr || new_size) {
                        // A fresh IDR replaces the prior prediction chain.
                        // Release that workspace before requesting contiguous memory.
                        encoded.session->encode_upload.reset();
                        encoder.reset();
                        encoder = std::make_unique<NvencH264>(device, headers.width, headers.height,
                                                             headers.lossless_444(), std::nullopt, encoded.session->placement);
                        encoded.session->encoder_width = headers.width;
                        encoded.session->encoder_height = headers.height;
                    }
                    // Clients receive the complete coded reconstruction. The
                    // crop is signalled in the encoded SPS.
                    const auto &source = *job.source;
                    std::shared_ptr<GemBuffer> pixels;
                    NvencH264Source input_layout;
                    TiledSurface reconstructed{};
                    if (headers.lossless_444()) {
                        const auto native = NvencH264::lossless_layout(headers.width, headers.height);
                        Linear444 coded{native.width, native.height, (native.width + 255U) & ~255U,
                                        (2 * native.width + 255U) & ~255U, native.format};
                        if (source.padded_444_upload)
                            coded.storage_height = source.linear_444().storage_height;
                        reconstructed.video_444 = native;
                        reconstructed.pixels = std::make_shared<GemBuffer>(
                            device, NvencH264::reconstruction_size(native));
                        pixels = pad_444_source(source, coded, encoded.session->encode_upload);
                        input_layout = coded;
                    } else {
                        const auto layout = NvencH264::input_layout(headers.width, headers.height);
                        reconstructed.layout = layout;
                        reconstructed.layout.width = encoded.session->coded_width;
                        reconstructed.layout.height = encoded.session->coded_height;
                        reconstructed.pixels = std::make_shared<GemBuffer>(
                            device, NvencH264::reconstruction_size(layout));
                        if (!source.backing && source.tiled && source.tiled->h264_prepared &&
                            source.tiled->layout.width == layout.width && source.tiled->layout.height == layout.height) {
                            pixels = source.tiled->pixels;
                            input_layout = NvencH264PreparedInput{source.tiled->layout};
                        } else if (!source.backing && source.tiled && source.tiled->h264_progressive &&
                            source.layout.width >= layout.width && source.layout.height >= layout.height &&
                            source.layout.width <= reconstructed.layout.width &&
                            source.layout.height <= reconstructed.layout.height &&
                            (NvencH264::can_retile_nv12(source.tiled->layout, layout) ||
                             NvencH264::can_stage_cropped_nv12(source.tiled->layout, layout))) {
                            pixels = source.tiled->pixels;
                            input_layout = source.tiled->layout;
                        } else {
                            pixels = linear_pixels(source);
                            input_layout = source.layout;
                        }
                    }
                    auto output = encoded.past_anchor
                        ? encoder->encode_b(vic_, pixels, input_layout, parameters, reconstructed.pixels)
                        : encoded.reference
                            ? encoder->encode_p(vic_, pixels, input_layout, parameters, reconstructed.pixels, &pipeline)
                            : encoder->encode_idr(vic_, pixels, input_layout, parameters, reconstructed.pixels);
                    packet = std::move(output.packet);
                    average_qp = output.average_qp;
                    tiled = std::move(reconstructed);
                } else if (job.early_vpp_output) {
                    output = std::move(job.early_vpp_output);
                } else if (auto prepared = prepare_vpp_encoder_input(job)) {
                    tiled = std::move(prepared);
                } else {
                    output = job.destination->backing;
                    const bool native_target = job.destination->native_layout.has_value();
                    const bool needs_storage = output ? output->poisoned() ||
                        (job.destination->split && job.destination->split->chroma->poisoned()) : !native_target;
                    if (needs_storage && job.destination->prime_shared())
                        throw std::runtime_error("DMA-BUF destination has unresolved work");
                    if (needs_storage || native_target) {
                        if (const auto coded = job.destination->private_hevc_encode_layout())
                            output = allocate(*coded, GemBuffer::Usage::cpu_read);
                        else {
                            const auto usage = !native_target && !job.destination->prime_shared() &&
                                !job.destination->encoder_vpp_output && job.destination->format == SurfaceFormat{Pixel420::nv12}
                                ? GemBuffer::Usage::cpu_read : GemBuffer::Usage::general;
                            output = allocate(job.destination->layout, usage);
                        }
                    }
                    const auto &source = *job.source;
                    const auto region = job.source_region.value_or(
                        VicRect{0, 0, source.layout.width - 1, source.layout.height - 1});
                    const auto destination_view = job.destination->linear_view(output);
                    const bool stage_source = needs_vic_linear_staging(source);
                    const bool stage_destination = needs_vic_linear_staging(*job.destination);
                    if ((stage_source || stage_destination) &&
                        aliases_linear_storage(source.linear_view(source.backing), destination_view))
                        throw std::invalid_argument("VIC input and output alias the same buffer");
                    auto target_view = destination_view;
                    if (stage_destination)
                        target_view = padded_vic_backing(device, job.destination->layout, GemBuffer::Usage::cpu_read);
                    const auto target_format = std::get<Pixel420>(job.destination->format);
                    if (job.transform.padding) {
                        if (!source.backing && !source.tiled)
                            throw std::invalid_argument("uninitialized VIC padding source");
                        vic_.blit_linear_420(source.linear_view(linear_pixels(source)), target_view,
                                             Pixel420::nv12, Pixel420::nv12,
                                             region, job.transform);
                    } else if (source.full_chroma()) {
                        if (source.tiled && source.tiled->video_444 && !source.imported_y412)
                            vic_.blit_444_to_420(source.tiled->pixels, {}, *source.tiled->video_444,
                                                target_view, target_format, region, job.transform);
                        else
                            vic_.blit_444_to_420(linear_pixels(source), source.linear_444(),
                                                target_view, target_format, region, job.transform);
                    } else if (source.native_layout && source.backing) {
                        vic_.blit_tiled_420(source.backing, {}, *source.native_layout, target_view,
                                            target_format, region, job.transform);
                    } else if (source.backing || source.native_layout) {
                        const auto linear = source.backing ? source.backing : allocate(source.layout);
                        auto source_view = source.linear_view(linear);
                        if (stage_source) {
                            auto staging = padded_vic_backing(device, source.layout);
                            copy_visible_high_depth(source_view, staging);
                            source_view = std::move(staging);
                        }
                        vic_.blit_linear_420(source_view, target_view, std::get<Pixel420>(source.format),
                                             target_format, region, job.transform);
                    } else if (source.tiled) {
                        detile(*source.tiled, target_view, target_format, region, job.transform);
                    } else {
                        throw std::invalid_argument("uninitialized VPP source");
                    }
                    if (stage_destination)
                        copy_visible_high_depth(target_view, destination_view);
                }
                // A reconstruction is only publishable with its complete coded packet.
                if (job.encode && packet.size() > job.encode->coded->element_size)
                    throw CodedBufferOverflow{};

                // AVC and HEVC decode give each picture its own GEM. Keep
                // that allocation immutable while an exported FD can own it.
                if (tiled && job.decode && job.destination->sharing == Surface::Sharing::native_allocation &&
                    (std::holds_alternative<H264DecodeData>(job.decode->data) ||
                     std::holds_alternative<HevcDecodeData>(job.decode->data))) {
                    const auto &layout = tiled->layout;
                    const auto &requested = *job.destination->native_layout;
                    if (tiled->pixels && !tiled->video_444 && !layout.vu_order &&
                        layout.format == requested.format && layout.block_height == requested.block_height &&
                        layout.width == requested.width && layout.height == requested.height &&
                        layout.stride == layout.uv_stride() && layout.uv_offset % (512U << layout.block_height) == 0) {
                        published_native = layout;
                        output = tiled->pixels;
                    }
                }
                if (project && job.destination->imported_y412) {
                    const auto &destination = *job.destination;
                    const auto &plane = *destination.imported_y412;
                    if (!tiled)
                        throw std::logic_error("missing native picture for Y412 projection");
                    output = destination.backing;
                    auto map = output->map_cpu();
                    download_tiled_y412(*tiled, destination.linear_444(), map.data() + plane.offset, plane.pitch);
                    map.finish();
                }
                if (project && tiled && !published_native && needs_vic_linear_staging(*job.destination)) {
                    const auto &destination = *job.destination;
                    const auto staging = padded_vic_backing(device, destination.layout, GemBuffer::Usage::cpu_read);
                    const auto &layout = destination.layout;
                    detile(*tiled, staging, std::get<Pixel420>(destination.format),
                           VicRect{0, 0, layout.width - 1, layout.height - 1}, {});
                    copy_visible_high_depth(staging, destination.linear_view(destination.backing));
                    output = destination.backing;
                }
                if (project && !published_native && (!output || output != job.destination->backing)) {
                    const auto &destination = *job.destination;
                    const auto layout = destination.layout;
                    if (tiled) {
                        output = destination.split || destination.native_layout ? allocate(layout) : destination.backing;
                        detile(*tiled, destination.format, output, layout,
                               VicRect{0, 0, layout.width - 1, layout.height - 1});
                    }
                    if (!output || (!destination.split && !destination.native_layout && output != destination.backing))
                        throw std::logic_error("PRIME2 projection was not updated");
                    if (destination.split) {
                        const auto pixels = std::get<Pixel420>(destination.format);
                        vic_.blit_linear_420({layout, output}, destination.linear_view(destination.backing), pixels, pixels);
                    }
                    if (!destination.native_layout)
                        output = destination.backing;
                }
                if (job.destination && job.destination->native_layout && !published_native)
                    output = store_native(*job.destination, output);
            } catch (const CodedBufferOverflow &) {
                result = VA_STATUS_ERROR_NOT_ENOUGH_BUFFER;
            } catch (const std::bad_alloc &) {
                result = VA_STATUS_ERROR_ALLOCATION_FAILED;
            } catch (const std::system_error &error) {
                result = error.code() == std::errc::not_enough_memory
                    ? VA_STATUS_ERROR_ALLOCATION_FAILED : failed;
            } catch (...) {
                result = failed;
            }
        }
        lock.lock();
        if (job.destination)
            job.destination->hevc_edges_ready = false;
        if (job.destination && result == VA_STATUS_SUCCESS) {
            if (early_vpp_job && early_vpp_error)
                early_vpp_job->early_vpp_status = VA_STATUS_ERROR_OPERATION_FAILED;
            else if (early_vpp_job && early_vpp_output)
                early_vpp_job->early_vpp_output = std::move(early_vpp_output);
            job.destination->padded_444_upload = false;
            job.destination->tiled = std::move(tiled);
            job.destination->backing = std::move(output);
            if (published_native)
                job.destination->native_layout = published_native;
            job.destination->resident = job.decode ? job.decode->id() : 0;
            job.destination->failure = VA_STATUS_SUCCESS;
        } else if (job.destination) {
            // Only this destination belongs to the failed operation.
            // Inputs keep their own results and report backing poison
            // through completed_status().
            job.destination->failure = result;
        }
        if (job.second_view) {
            auto &surface = *job.second_view;
            surface.hevc_edges_ready = false;
            if (result == VA_STATUS_SUCCESS) {
                surface.padded_444_upload = false;
                surface.tiled = std::move(second_tiled);
                surface.backing.reset();
                surface.resident = std::get<HevcMultiviewData>(job.decode->data).pictures[1].id;
            }
            surface.failure = result;
            --surface.pending;
        }
        if (result != VA_STATUS_SUCCESS && job.decode) {
            if (job.decode->vp9)
                job.decode->vp9->failed = true;
            else if (project || job.second_view ||
                     std::holds_alternative<Vp8DecodeData>(job.decode->data) ||
                     std::holds_alternative<Mpeg2DecodeData>(job.decode->data) ||
                     std::holds_alternative<Mpeg4DecodeData>(job.decode->data) ||
                     std::holds_alternative<Vc1DecodeData>(job.decode->data))
                job.decode->session->failed = true;
        }
        if (job.encode) {
            auto &coded = *job.encode->coded;
            job.encode->session->needs_idr = result != VA_STATUS_SUCCESS;
            if (result == VA_STATUS_SUCCESS) {
                if (std::holds_alternative<NvencIdrParameters>(job.encode->parameters))
                    job.source->used_by_avc_encoder = true;
                coded.bytes = std::move(packet);
                coded.segment.size = coded.bytes.size();
                coded.segment.buf = coded.bytes.data();
                coded.segment.status = average_qp;
            } else if (result == VA_STATUS_ERROR_NOT_ENOUGH_BUFFER) {
                coded.segment.status = VA_CODED_BUF_STATUS_FRAME_SIZE_OVERFLOW;
            }
            coded.coded_result = result;
            coded.queued = false;
            if (job.encode->reference)
                --job.encode->reference->pending;
            if (job.encode->past_anchor)
                --job.encode->past_anchor->pending;
        }
        if (job.source)
            --job.source->pending;
        if (job.decode)
            for (auto &ref : job.decode->refs)
                --ref.surface->pending;
        if (job.destination)
            --job.destination->pending;
        active = nullptr;
        ready_.notify_all();
        lock.unlock();
        job = {};
        lock.lock();
    }
}

}  // namespace tegra::va
