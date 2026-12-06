#pragma once

#include "nvdec_mpeg2_setup.hpp"
#include "vic.hpp"

namespace tegra {

struct Mpeg2Backing;

class Mpeg2Decoded {
public:
    const BlockLinear420 layout;
    bool poisoned() const;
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
    explicit NvdecMpeg2(std::shared_ptr<const DrmDevice> device);
    ~NvdecMpeg2();

    static constexpr unsigned stream_buffer_bytes = 1576960;
    static constexpr unsigned max_payload_bytes = stream_buffer_bytes - 4096 - mpeg2_eos_bytes;
    static constexpr unsigned max_slices = 4096 / sizeof(std::uint32_t);
    static bool supports_extent(unsigned width, unsigned height);

    // Decode one progressive frame. A P picture uses its forward anchor.
    // A B picture needs both anchors, in display order.
    Mpeg2Decoded decode(const Mpeg2Picture &picture, const Mpeg2SliceStream &stream,
                        const Mpeg2Decoded *forward = nullptr, const Mpeg2Decoded *backward = nullptr);

private:
    struct Workspace;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    std::unique_ptr<Workspace> work_;
    std::shared_ptr<Mpeg2Backing> pending_;
    std::array<std::shared_ptr<const Mpeg2Backing>, 2> pending_anchors_;
    std::uint32_t picture_index_ = 0;
    bool needs_intra_ = true;
    std::mutex mutex_;
};

} // namespace tegra
