#pragma once

#include "vic.hpp"

namespace tegra {

struct NvencHevcReconstruction {
    std::vector<std::byte> luma, chroma;
};

// Native encoder reference storage, kept alive by the encoded picture.
class NvencHevcSurface {
public:
    ~NvencHevcSurface() = default;
    BlockLinear420 layout() const { return layout_; }
    bool poisoned() const;
    void detile(Vic42 &vic, std::shared_ptr<GemBuffer> destination, Nv12Layout destination_layout,
                std::optional<VicRect> source_region = std::nullopt) const;

    NvencHevcSurface(const NvencHevcSurface &) = delete;
    NvencHevcSurface &operator=(const NvencHevcSurface &) = delete;

private:
    friend class NvencHevc;
    NvencHevcSurface(std::shared_ptr<GemBuffer> luma, std::shared_ptr<GemBuffer> chroma, BlockLinear420 layout)
        : luma_(std::move(luma)), chroma_(std::move(chroma)), layout_(layout) {}

    std::shared_ptr<GemBuffer> luma_, chroma_;
    BlockLinear420 layout_;
};

struct NvencHevcResult {
    std::vector<std::byte> packet;
    std::uint64_t intra_cells, inter_cells; // Counts in 8×8 units.
    std::shared_ptr<const NvencHevcSurface> reconstruction;
};

// Direct progressive Main and Main10 encoder with one L0 reference. Source surfaces cover the
// coded rectangle, including right and bottom padding.
class NvencHevc {
public:
    NvencHevc(std::shared_ptr<const DrmDevice> device, unsigned width, unsigned height, Pixel420 format);
    ~NvencHevc();

    Nv12Layout source_layout() const;
    NvencHevcResult encode_idr(Vic42 &vic, std::shared_ptr<GemBuffer> source, unsigned qp);
    NvencHevcResult encode_p(Vic42 &vic, std::shared_ptr<GemBuffer> source, unsigned qp);
    // Snapshot the most recent native reconstruction for format qualification.
    NvencHevcReconstruction snapshot_reconstruction();
    std::vector<std::byte> download_reconstruction(Vic42 &vic,
        std::shared_ptr<const NvencHevcSurface> retained = {});

private:
    NvencHevcResult encode(Vic42 &vic, std::shared_ptr<GemBuffer> source, unsigned qp, bool predicted);
    struct Workspace;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    const unsigned width_, height_;
    std::unique_ptr<Workspace> work_;
    std::mutex mutex_;
    unsigned index_ = 0;
    bool failed_ = false; // Retire this workspace after an ambiguous or invalid completion.
};

}  // namespace tegra
