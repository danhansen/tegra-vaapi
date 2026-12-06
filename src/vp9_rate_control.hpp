#pragma once

#include <cstddef>
#include <memory>
#include <tuple>

namespace tegra {

struct Vp9RateSettings {
    unsigned target, peak, buffer, initial_fullness, frame_rate, min_quantizer, max_quantizer;
    bool variable;

    bool operator==(const Vp9RateSettings &other) const
    {
        return std::tie(target, peak, buffer, initial_fullness, frame_rate, min_quantizer, max_quantizer, variable) ==
            std::tie(other.target, other.peak, other.buffer, other.initial_fullness, other.frame_rate,
                     other.min_quantizer, other.max_quantizer, other.variable);
    }
};

class Vp9RateControl {
public:
    struct Picture {
        unsigned qindex, filter;
    };

    static bool available();
    Vp9RateControl(unsigned width, unsigned height, const Vp9RateSettings &settings);
    ~Vp9RateControl();

    Picture start_picture(bool key);
    void finish_picture(bool key, std::size_t bytes);
    bool matches(unsigned width, unsigned height, const Vp9RateSettings &settings) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    unsigned width_, height_;
    Vp9RateSettings settings_;
};

}  // namespace tegra
