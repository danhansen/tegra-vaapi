#pragma once

#include "gem.hpp"

#include <array>
#include <mutex>
#include <optional>

namespace tegra {

struct ArgbLayout {
    std::uint32_t width, height, stride;
    std::size_t size() const;
};

struct Nv12Layout {
    std::uint32_t width, height, stride;
    std::size_t luma_offset = 0, chroma_offset = 0;
    std::uint32_t storage_rows = 0; // Zero uses the visible height.
    std::uint32_t plane_rows() const { return storage_rows ? storage_rows : height; }
    void align_plane_rows()
    {
        // Four-row groups in both planes, including half-height chroma.
        storage_rows = (height + 7) & ~7U;
    }
    std::size_t luma_size() const { return std::size_t(stride) * plane_rows(); }
    std::size_t uv_offset() const { return chroma_offset ? chroma_offset : luma_offset + luma_size(); }
    std::size_t size() const;
};

struct P010Layout {
    std::uint32_t width, height, stride; // Stride in bytes.
    std::size_t luma_offset = 0, chroma_offset = 0;
    std::uint32_t storage_rows = 0;
    Nv12Layout storage() const { return {width, height, stride, luma_offset, chroma_offset, storage_rows}; }
    std::size_t size() const;
};

using P012Layout = P010Layout; // Same storage width and pitch as P010.

// External linear surfaces can have independently pitched GEM planes.
struct Linear420View {
    Nv12Layout layout;
    std::shared_ptr<GemBuffer> luma;
    std::shared_ptr<GemBuffer> chroma{};
    unsigned chroma_pitch = 0;
};

enum class Pixel420 { nv12, p010, p012 };

// Tegra194 4:2:0 surfaces in pitch-aligned, sector-swizzled GOB storage.
struct BlockLinear420 {
    std::uint32_t width, height, stride, block_height;
    std::size_t uv_offset;
    bool vu_order;
    Pixel420 format = Pixel420::nv12;
    std::uint32_t chroma_stride = 0; // Zero means the same byte pitch as luma.
    std::uint32_t uv_stride() const { return chroma_stride ? chroma_stride : stride; }
    std::size_t luma_size() const;
    std::size_t chroma_size(bool separate = false) const;
};

enum class Pixel444 { nv24, p410, p412 };

unsigned sample_bytes(Pixel444 format);

struct Linear444 {
    std::uint32_t width, height, stride, chroma_stride; // Pitches in bytes.
    Pixel444 format;
    unsigned storage_height = 0; // Bottom padding in each plane.
    std::size_t luma_size() const;
    std::size_t chroma_size() const;
    std::size_t size() const { return luma_size() + chroma_size(); }
};

struct BlockLinear444 {
    std::uint32_t width, height, stride, chroma_stride, block_height;
    std::size_t uv_offset; // Zero for two separate GEM objects.
    Pixel444 format;
    std::size_t luma_size() const;
    std::size_t chroma_size(bool separate = false) const;
};

struct VicRect {
    std::uint32_t left, top, right, bottom;
};

enum class VicMatrix { bt601, bt709 };

struct VicColor {
    VicMatrix input_matrix, output_matrix;
    bool input_limited, output_limited;
};

struct VicPadding {
    VicRect inset;
    bool limited;
};

struct VicTransform {
    bool flip_x = false, flip_y = false, transpose = false;
    std::optional<VicColor> color{};
    std::optional<VicPadding> padding{};
    explicit operator bool() const { return flip_x || flip_y || transpose; }
};

constexpr std::size_t vic42_config_size = 2960;
using Vic42Config = std::array<std::byte, vic42_config_size>;

// Pure serialization of the documented VIC4.2 firmware fields.
Vic42Config vic42_fill_config(ArgbLayout layout, VicRect rect, std::uint32_t argb);
Vic42Config vic42_nv12_config(Nv12Layout source, Nv12Layout destination);

class VicInputDependency {
    friend class NvdecH264;
    friend class Vic42;

    VicInputDependency(const std::shared_ptr<const DrmDevice> &device,
                       const std::shared_ptr<const Syncpoint> &syncpoint,
                       std::uint32_t threshold, bool *pending_after_submit)
        : device(device), syncpoint(syncpoint), threshold(threshold),
          pending_after_submit(pending_after_submit) {}

    std::shared_ptr<const DrmDevice> device;
    std::shared_ptr<const Syncpoint> syncpoint;
    std::uint32_t threshold;
    bool *pending_after_submit;
};

class Vic42 {
public:
    explicit Vic42(std::shared_ptr<const DrmDevice> device);

    void fill(std::shared_ptr<GemBuffer> destination, ArgbLayout layout, VicRect rect,
              std::uint32_t argb, std::uint32_t output_syncobj = 0);

    void blit_nv12(std::shared_ptr<GemBuffer> source, Nv12Layout source_layout,
                   std::shared_ptr<GemBuffer> destination, Nv12Layout destination_layout,
                   std::optional<VicRect> source_region = std::nullopt,
                   std::optional<VicRect> destination_region = std::nullopt);

    void blit_p010(std::shared_ptr<GemBuffer> source, P010Layout source_layout,
                   std::shared_ptr<GemBuffer> destination, P010Layout destination_layout,
                   std::optional<VicRect> source_region = std::nullopt,
                   std::optional<VicRect> destination_region = std::nullopt);

    void blit_linear_420(Linear420View source, Linear420View destination,
                         Pixel420 source_format, Pixel420 destination_format,
                         std::optional<VicRect> source_region = std::nullopt, VicTransform transform = {});

    void tile_420(std::shared_ptr<GemBuffer> source, Nv12Layout source_layout,
                  std::shared_ptr<GemBuffer> destination, BlockLinear420 destination_layout,
                  std::optional<VicRect> source_region = std::nullopt);

    void blit_tiled_nv12(std::shared_ptr<GemBuffer> source, BlockLinear420 source_layout,
                     std::shared_ptr<GemBuffer> destination, BlockLinear420 destination_layout,
                     VicRect source_region);

    void tile_p010(std::shared_ptr<GemBuffer> source, P010Layout source_layout,
                   std::shared_ptr<GemBuffer> destination, BlockLinear420 destination_layout,
                   std::optional<VicRect> source_region = std::nullopt);

    void tile_p012(std::shared_ptr<GemBuffer> source, P012Layout source_layout,
                    std::shared_ptr<GemBuffer> destination, BlockLinear420 destination_layout);

    void detile_420(std::shared_ptr<GemBuffer> source, BlockLinear420 source_layout,
                    std::shared_ptr<GemBuffer> destination, Nv12Layout destination_layout,
                    std::optional<VicRect> source_region = std::nullopt,
                    const VicInputDependency *dependency = nullptr);

    void detile_p010(std::shared_ptr<GemBuffer> source, BlockLinear420 source_layout,
                     std::shared_ptr<GemBuffer> destination, P010Layout destination_layout,
                     std::optional<VicRect> source_region = std::nullopt);

    void detile_p012(std::shared_ptr<GemBuffer> source, BlockLinear420 source_layout,
                     std::shared_ptr<GemBuffer> destination, P012Layout destination_layout,
                     std::optional<VicRect> source_region = std::nullopt);

    void detile_planes_420(std::shared_ptr<GemBuffer> luma, std::shared_ptr<GemBuffer> chroma,
                           BlockLinear420 source_layout, std::shared_ptr<GemBuffer> destination,
                           Nv12Layout destination_layout, std::optional<VicRect> source_region);

    void blit_tiled_420(std::shared_ptr<GemBuffer> luma, std::shared_ptr<GemBuffer> chroma,
                        BlockLinear420 source_layout, Linear420View destination, Pixel420 destination_format,
                        std::optional<VicRect> source_region = std::nullopt, VicTransform transform = {},
                        const VicInputDependency *dependency = nullptr);

    void tile_444(std::shared_ptr<GemBuffer> source, Linear444 source_layout,
                  std::shared_ptr<GemBuffer> destination, BlockLinear444 destination_layout);

    // Pass an empty chroma buffer to read both planes from the luma buffer.
    void detile_444(std::shared_ptr<GemBuffer> luma, std::shared_ptr<GemBuffer> chroma,
                    BlockLinear444 source_layout, std::shared_ptr<GemBuffer> destination,
                    Linear444 destination_layout, std::optional<VicRect> source_region = std::nullopt);

    void blit_444_to_420(std::shared_ptr<GemBuffer> source, Linear444 source_layout,
                         Linear420View destination, Pixel420 format, VicRect source_region, VicTransform transform);
    void blit_444_to_420(std::shared_ptr<GemBuffer> luma, std::shared_ptr<GemBuffer> chroma,
                         BlockLinear444 source_layout, Linear420View destination, Pixel420 format,
                         VicRect source_region, VicTransform transform);

private:
    void tile(std::shared_ptr<GemBuffer> source, Nv12Layout source_layout,
              std::shared_ptr<GemBuffer> destination, BlockLinear420 destination_layout,
              std::optional<VicRect> source_region);

    struct Planes {
        std::shared_ptr<GemBuffer> buffer;
        std::size_t luma = 0, chroma = 0;
        std::size_t chroma_offset = 0;
        std::uint32_t relocation_flags = 0;
        std::shared_ptr<GemBuffer> separate_chroma{};
        std::size_t luma_offset = 0;

        std::size_t uv() const { return separate_chroma || chroma_offset ? chroma_offset : luma_offset + luma; }
        std::size_t extent() const { return chroma && !separate_chroma ? uv() + chroma : luma_offset + luma; }
    };
    static Planes linear_planes(std::shared_ptr<GemBuffer> buffer, Nv12Layout layout);
    static Planes linear_planes(const Linear420View &view, Pixel420 format);
    void submit(const Vic42Config &config, const Planes &destination, const Planes &source,
                std::uint32_t output_syncobj = 0, const VicInputDependency *dependency = nullptr);

    std::mutex mutex_;
    std::shared_ptr<EngineChannel> engine_;
    Syncpoint syncpoint_;
    std::shared_ptr<GemBuffer> config_;
    std::shared_ptr<GemBuffer> filters_;
    ChannelMapping config_map_;
    ChannelMapping filter_map_;
    // A failed submit or wait terminates this session. Keep its storage owned
    // until teardown and never reuse it for another job.
    std::shared_ptr<const Syncpoint> pending_dependency_;
    std::unique_ptr<ChannelMapping> pending_destination_;
    std::unique_ptr<ChannelMapping> pending_destination_chroma_;
    std::unique_ptr<ChannelMapping> pending_source_;
    std::unique_ptr<ChannelMapping> pending_chroma_;
};

}  // namespace tegra
