#pragma once

#include "hevc_packed_prefix.hpp"
#include "hevc_slice.hpp"
#include "nvenc_rate_control.hpp"
#include "vic.hpp"

#include <exception>
#include <functional>
#include <variant>

namespace tegra {

using NvencHevcFormat = std::variant<Pixel420, Pixel444>;

// Upload a tightly packed CPU image directly into the coded Main10 footprint.
void copy_hevc_420_upload(const std::byte *input, unsigned pitch, unsigned width, unsigned height,
                           std::byte *output, Nv12Layout coded, bool high_depth);
// Extend the visible edges to the coded size. If VIC copied the visible
// pixels already, leave that rectangle in the destination intact.
void copy_hevc_420_edges(const std::byte *input, std::size_t input_length, Nv12Layout visible,
                         std::byte *output, std::size_t output_length, Nv12Layout coded,
                         bool high_depth, bool copy_visible);

enum class NvencHevcCoding { cu8, cu16_vbr, cu16_cqp, lossless444 };

constexpr bool hevc_sps_reference_mode(NvencHevcCoding coding)
{
    return coding == NvencHevcCoding::cu16_cqp || coding == NvencHevcCoding::lossless444;
}

struct NvencHevcReconstruction {
    std::vector<std::byte> luma, chroma;
};

// Native encoder reference storage, kept alive by the encoded picture.
class NvencHevcSurface {
public:
    ~NvencHevcSurface() = default;
    BlockLinear420 layout() const { return std::get<BlockLinear420>(layout_); }
    BlockLinear444 layout_444() const { return std::get<BlockLinear444>(layout_); }
    unsigned visible_width() const { return visible_width_; }
    unsigned visible_height() const { return visible_height_; }
    bool poisoned() const;
    void blit(Vic42 &vic, Linear420View destination, Pixel420 format, std::optional<VicRect> region,
              VicTransform transform) const;
    void detile(Vic42 &vic, std::shared_ptr<GemBuffer> destination, Nv12Layout destination_layout,
                std::optional<VicRect> source_region = std::nullopt) const;

    void detile(Vic42 &vic, std::shared_ptr<GemBuffer> destination, Linear444 destination_layout,
                std::optional<VicRect> source_region = std::nullopt) const;

    NvencHevcSurface(const NvencHevcSurface &) = delete;
    NvencHevcSurface &operator=(const NvencHevcSurface &) = delete;

private:
    friend class NvencHevc;
    using Layout = std::variant<BlockLinear420, BlockLinear444>;
    NvencHevcSurface(std::shared_ptr<GemBuffer> luma, std::shared_ptr<GemBuffer> chroma,
                     Layout layout, unsigned width, unsigned height)
        : luma_(std::move(luma)), chroma_(std::move(chroma)), layout_(layout),
          visible_width_(width), visible_height_(height) {}

    std::shared_ptr<GemBuffer> luma_, chroma_;
    Layout layout_;
    unsigned visible_width_, visible_height_;
};

struct NvencHevcResult {
    std::vector<std::byte> packet;
    std::uint64_t intra_cells, inter_cells; // Counts in 8×8 units.
    unsigned average_qp;
    std::shared_ptr<const NvencHevcSurface> reconstruction;
};

struct NvencHevcVui {
    std::optional<unsigned> aspect_idc;
    unsigned sar_width = 0, sar_height = 0;
    unsigned units_in_tick = 0, time_scale = 0;
    bool neutral_chroma = false;
    bool bitstream_restriction = false;

    void validate() const;
    bool operator==(const NvencHevcVui &other) const
    {
        return aspect_idc == other.aspect_idc && sar_width == other.sar_width &&
               sar_height == other.sar_height && units_in_tick == other.units_in_tick &&
               time_scale == other.time_scale && neutral_chroma == other.neutral_chroma &&
               bitstream_restriction == other.bitstream_restriction;
    }
};

struct NvencHevcOrder {
    unsigned poc;
    unsigned ip_period;
};

// The sole display worker owns the following queued job until it is popped.
struct HevcInputPreparation {
    bool ready = false;
    std::exception_ptr failure;
};

struct HevcNextInput {
    std::shared_ptr<GemBuffer> linear;
    HevcInputPreparation *result = nullptr;
};

struct HevcInputPipeline {
    bool prepared;
    std::function<HevcNextInput()> next;
};

// Direct progressive HEVC encoder. Source surfaces cover the coded rectangle,
// including right and bottom padding.
class NvencHevc {
public:
    NvencHevc(std::shared_ptr<const DrmDevice> device, unsigned width, unsigned height, NvencHevcFormat format,
              unsigned level = 153, std::optional<NvencRateControl> rate = std::nullopt,
              NvencHevcCoding coding = NvencHevcCoding::cu8, unsigned intra_period = 0,
              std::shared_ptr<CodecPlacement> placement = {});
    ~NvencHevc();

    static constexpr unsigned min_width = 320, min_height = 240;
    static constexpr unsigned max_width = 3840, max_height = 2160;
    static constexpr unsigned max_coded_height = (max_height + 31) & ~31U;
    static bool valid_extent(unsigned width, unsigned height);
    static bool valid_level(unsigned level, unsigned width, unsigned height, unsigned frame_rate = 0);
    Nv12Layout source_layout() const;
    static Nv12Layout source_layout_420(unsigned width, unsigned height, Pixel420 format);
    Linear444 source_layout_444() const;
    // Set order on every picture of a reordered GOP, starting with zero at IDR.
    NvencHevcResult encode_idr(Vic42 &vic, std::shared_ptr<GemBuffer> source, int qp,
                               const std::optional<NvencRateControl> &rate = std::nullopt, bool reset_rate = false,
                               unsigned frame_rate = 0, std::optional<NvencHevcOrder> order = std::nullopt,
                               std::optional<NvencHevcVui> vui = std::nullopt, const HevcPackedPrefix &prefix = {},
                               const HevcCqpClientHeaders *client = nullptr);
    NvencHevcResult encode_p(Vic42 &vic, std::shared_ptr<GemBuffer> source, int qp,
                               const std::optional<NvencRateControl> &rate = std::nullopt, bool reset_rate = false,
                               std::optional<NvencHevcOrder> order = std::nullopt,
                               const HevcPackedPrefix &prefix = {}, const HevcCqpClientHeaders *client = nullptr,
                               const HevcInputPipeline *pipeline = nullptr);
    NvencHevcResult encode_b(Vic42 &vic, std::shared_ptr<GemBuffer> source, int qp, NvencHevcOrder order,
                             const std::optional<NvencRateControl> &rate = std::nullopt, bool reset_rate = false,
                             const HevcPackedPrefix &prefix = {});
    // Snapshot the most recent native reconstruction for format qualification.
    NvencHevcReconstruction snapshot_reconstruction();
    std::vector<std::byte> download_reconstruction(Vic42 &vic,
        std::shared_ptr<const NvencHevcSurface> retained = {});

private:
    enum class PictureType : unsigned { p = 0, b = 1, idr = 3 };
    NvencHevcResult encode(Vic42 &vic, std::shared_ptr<GemBuffer> source, int qp, PictureType type,
                           const std::optional<NvencRateControl> &update, bool reset_rate, unsigned frame_rate,
                           std::optional<NvencHevcOrder> order,
                           std::optional<NvencHevcVui> vui, const HevcPackedPrefix &prefix,
                           const HevcCqpClientHeaders *client, const HevcInputPipeline *pipeline = nullptr);
    struct Workspace;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    const unsigned width_, height_, level_, intra_period_;
    const NvencHevcCoding coding_;
    std::optional<NvencRateControl> rate_;
    std::unique_ptr<Workspace> work_;
    std::mutex mutex_;
    unsigned index_ = 0;
    bool failed_ = false; // Retire this workspace after an ambiguous or invalid completion.
};

}  // namespace tegra
