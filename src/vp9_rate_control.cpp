#include "vp9_rate_control.hpp"

#include <algorithm>
#include <cstdint>
#include <stdexcept>

#ifdef TEGRA_VPX_RTC
#include <vp9/ratectrl_rtc.h>
#endif

namespace tegra {

struct Vp9RateControl::Impl {
#ifdef TEGRA_VPX_RTC
    std::unique_ptr<libvpx::VP9RateControlRTC> controller;
#endif
};

bool Vp9RateControl::available()
{
#ifdef TEGRA_VPX_RTC
    return true;
#else
    return false;
#endif
}

Vp9RateControl::Vp9RateControl(unsigned width, unsigned height, const Vp9RateSettings &settings)
    : impl_(std::make_unique<Impl>()), width_(width), height_(height), settings_(settings)
{
#ifdef TEGRA_VPX_RTC
    const auto milliseconds = [&](unsigned bits) { return std::uint64_t(bits) * 1000 / settings.target; };
    const int target_kbps = (settings.target + 500) / 1000;
    libvpx::VP9RateControlRtcConfig config;
    config.width = width;
    config.height = height;
    config.target_bandwidth = target_kbps;
    config.layer_target_bitrate[0] = target_kbps;
    config.buf_initial_sz = milliseconds(settings.initial_fullness);
    config.buf_optimal_sz = milliseconds(settings.buffer / 2);
    config.buf_sz = milliseconds(settings.buffer);
    config.framerate = double(settings.frame_rate & 0xffffU) / std::max(1U, settings.frame_rate >> 16);
    config.rc_mode = settings.variable ? VPX_VBR : VPX_CBR;
    config.min_quantizer = config.min_quantizers[0] = settings.min_quantizer;
    config.max_quantizer = config.max_quantizers[0] = settings.max_quantizer;
    config.max_intra_bitrate_pct = 0; // Key-picture bursts are budgeted by the controller.
    config.max_inter_bitrate_pct = settings.variable ? 100ULL * settings.peak / settings.target : 0;
    impl_->controller = libvpx::VP9RateControlRTC::Create(config);
    if (!impl_->controller)
        throw std::runtime_error("could not initialize VP9 rate control");
#else
    throw std::logic_error("VP9 rate control requires libvpx RTC");
#endif
}

Vp9RateControl::~Vp9RateControl() = default;

#ifdef TEGRA_VPX_RTC
static libvpx::VP9FrameParamsQpRTC frame_parameters(bool key)
{
    return {key ? libvpx::RcFrameType::kKeyFrame : libvpx::RcFrameType::kInterFrame, 0, 0};
}
#endif

Vp9RateControl::Picture Vp9RateControl::start_picture([[maybe_unused]] bool key)
{
#ifdef TEGRA_VPX_RTC
    auto &controller = *impl_->controller;
    if (controller.ComputeQP(frame_parameters(key)) != libvpx::FrameDropDecision::kOk)
        throw std::runtime_error("unexpected VP9 rate-control frame drop");
    return {static_cast<unsigned>(controller.GetQP()), static_cast<unsigned>(controller.GetLoopfilterLevel())};
#else
    throw std::logic_error("VP9 rate control requires libvpx RTC");
#endif
}

void Vp9RateControl::finish_picture([[maybe_unused]] bool key, [[maybe_unused]] std::size_t bytes)
{
#ifdef TEGRA_VPX_RTC
    impl_->controller->PostEncodeUpdate(bytes, frame_parameters(key));
#else
    throw std::logic_error("VP9 rate control requires libvpx RTC");
#endif
}

bool Vp9RateControl::matches(unsigned width, unsigned height, const Vp9RateSettings &settings) const
{
    return width == width_ && height == height_ && settings == settings_;
}

}  // namespace tegra
