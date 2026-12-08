#pragma once

#include "nvdec_mpeg2_setup.hpp"
#include "nvdec_vc1_setup.hpp"
#include "nvdec_mpeg4_setup.hpp"
#include "vic.hpp"

namespace tegra {

struct Mpeg2Backing;

class Mpeg2Decoded {
public:
    const BlockLinear420 layout;
    bool poisoned() const;
    void blit(Vic42 &vic, Linear420View destination, Pixel420 format, std::optional<VicRect> region,
              VicTransform transform) const;
    void detile(Vic42 &vic, const std::shared_ptr<GemBuffer> &destination, Nv12Layout target,
                std::optional<VicRect> region = std::nullopt) const;

private:
    friend class NvdecMpeg2;
    Mpeg2Decoded(std::shared_ptr<const Mpeg2Backing> backing, BlockLinear420 layout, bool anchor)
        : layout(layout), backing_(std::move(backing)), anchor_(anchor) {}

    std::shared_ptr<const Mpeg2Backing> backing_;
    const bool anchor_;
};

class NvdecMpeg2 {
public:
    explicit NvdecMpeg2(std::shared_ptr<const DrmDevice> device, std::shared_ptr<CodecPlacement> placement = {});
    ~NvdecMpeg2();

    static constexpr unsigned min_width = 320, min_height = 240;
    static constexpr unsigned max_width = 1920, max_height = 1080;
    static bool supports_extent(unsigned width, unsigned height);
    static constexpr unsigned mpeg4_min_width = 160, mpeg4_min_height = 120;
    static bool supports_mpeg4_extent(unsigned width, unsigned height)
    {
        return width >= mpeg4_min_width && width <= max_width &&
               height >= mpeg4_min_height && height <= max_height &&
               width % 2 == 0 && height % 2 == 0;
    }
    static std::size_t max_mpeg4_payload_bytes(unsigned width, unsigned height);
    static unsigned max_slices(unsigned width, unsigned height);
    static std::size_t max_payload_bytes(unsigned width, unsigned height);
    static std::size_t max_vc1_payload_bytes(unsigned width, unsigned height);

    // Decode one frame picture. A P picture uses its forward anchor.
    // A B picture needs both anchors, in display order.
    Mpeg2Decoded decode(const Mpeg2Picture &picture, const Mpeg2SliceStream &stream,
                        const Mpeg2Decoded *forward = nullptr, const Mpeg2Decoded *backward = nullptr);
    Mpeg2Decoded decode(const Mpeg4Picture &picture, const std::byte *vop, std::size_t vop_size,
                        const Mpeg2Decoded *forward = nullptr, const Mpeg2Decoded *backward = nullptr);

    Mpeg2Decoded decode(const Vc1Picture &picture, const std::vector<std::byte> &annex_b,
                        const Mpeg2Decoded *forward = nullptr, const Mpeg2Decoded *backward = nullptr);

    // Both fields are validated before submission and share the same output backing.
    Mpeg2Decoded decode_fields(const Mpeg2Picture &first, const Mpeg2SliceStream &first_stream,
                               const Mpeg2Picture &second, const Mpeg2SliceStream &second_stream,
                               const Mpeg2Decoded *forward = nullptr, const Mpeg2Decoded *backward = nullptr);

    Mpeg2Decoded decode_fields(const Vc1Picture &picture, const std::vector<std::byte> &first,
                               const std::vector<std::byte> &second,
                               const Mpeg2Decoded *forward = nullptr, const Mpeg2Decoded *backward = nullptr);

private:
    Mpeg2Decoded submit_picture(MpegVersion version, unsigned type, const BlockLinear420 &layout,
                                const Mpeg2FirmwareSetup &setup, const std::vector<std::byte> &stream,
                                const std::vector<std::uint32_t> &offsets,
                                const std::array<const Mpeg2Decoded *, 2> &references,
                                std::shared_ptr<const Mpeg2Backing> output = {});
    struct Workspace;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    std::unique_ptr<Workspace> work_;
    std::shared_ptr<const Mpeg2Backing> pending_;
    std::array<std::shared_ptr<const Mpeg2Backing>, 2> pending_anchors_;
    Mpeg4FieldTiming mpeg4_timing_;
    std::uint32_t picture_index_ = 0;
    bool needs_intra_ = true;
    std::mutex mutex_;
};

} // namespace tegra
