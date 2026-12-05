#pragma once

#include "gem.hpp"

#include <array>
#include <mutex>

namespace tegra {

struct ArgbLayout {
    std::uint32_t width, height, stride;
    std::size_t size() const;
};

struct VicRect {
    std::uint32_t left, top, right, bottom;
};

constexpr std::size_t vic42_config_size = 2960;
using Vic42Config = std::array<std::byte, vic42_config_size>;

// Pure serialization of the documented VIC4.2 firmware fields.
Vic42Config vic42_fill_config(ArgbLayout layout, VicRect rect, std::uint32_t argb);

class Vic42 {
public:
    explicit Vic42(std::shared_ptr<const DrmDevice> device);

    void fill(std::shared_ptr<GemBuffer> destination, ArgbLayout layout, VicRect rect,
              std::uint32_t argb);

private:
    std::mutex mutex_;
    std::shared_ptr<EngineChannel> engine_;
    Syncpoint syncpoint_;
    std::shared_ptr<GemBuffer> config_;
    std::shared_ptr<GemBuffer> filters_;
    ChannelMapping config_map_;
    ChannelMapping filter_map_;
    // A failed submit or wait terminates this session. Keep its storage owned
    // until teardown and never reuse it for another job.
    std::unique_ptr<ChannelMapping> pending_destination_;
};

}  // namespace tegra
