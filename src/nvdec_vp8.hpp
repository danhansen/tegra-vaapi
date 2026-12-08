#pragma once

#include "vic.hpp"
#include "vp8_header.hpp"

namespace tegra {

struct Vp8Backing;

class Vp8Decoded {
public:
    const BlockLinear420 layout;
    const bool visible;

    void blit(Vic42 &vic, Linear420View destination, Pixel420 format, std::optional<VicRect> region,
              VicTransform transform) const;
    void detile(Vic42 &vic, const std::shared_ptr<GemBuffer> &destination, Nv12Layout target,
                std::optional<VicRect> region = std::nullopt) const;
    bool poisoned() const;

private:
    friend class NvdecVp8;
    Vp8Decoded(std::shared_ptr<const Vp8Backing> backing, BlockLinear420 layout, bool visible)
        : layout(layout), visible(visible), backing_(std::move(backing)) {}

    std::shared_ptr<const Vp8Backing> backing_;
};

// Xavier VP8 decode with per-stream firmware history and reference pictures.
class NvdecVp8 {
public:
    explicit NvdecVp8(std::shared_ptr<const DrmDevice> device, std::shared_ptr<CodecPlacement> placement = {});
    ~NvdecVp8();

    static constexpr unsigned min_width = 48, min_height = 16;
    static constexpr unsigned max_width = 4096, max_height = 4096;
    static constexpr std::size_t max_packet_bytes = 1572864 - 4096;
    static bool supports_extent(unsigned width, unsigned height);
    Vp8Decoded decode(const std::vector<std::byte> &packet);
    Vp8Decoded decode_coded(const std::vector<std::byte> &partitions, const Vp8Frame &frame,
                            const std::array<const Vp8Decoded *, 3> &references);

private:
    struct Workspace;
    using References = std::array<std::shared_ptr<const Vp8Backing>, 3>;
    Vp8Decoded submit_picture(const std::vector<std::byte> &packet, const Vp8Frame &frame,
                              const References &inputs);

    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    std::unique_ptr<Workspace> work_;
    Vp8Dimensions dimensions_;
    References references_{};
    References pending_references_{};
    std::shared_ptr<Vp8Backing> pending_;
    std::uint32_t picture_index_ = 0;
    std::mutex mutex_;
};

}  // namespace tegra
