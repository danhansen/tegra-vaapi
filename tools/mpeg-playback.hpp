#pragma once

#include "nvdec_mpeg2.hpp"

#include <iostream>
#include <stdexcept>

namespace tegra::tools {

class MpegPlayback {
public:
    explicit MpegPlayback(const char *node)
        : device_(std::make_shared<tegra::DrmDevice>(node)), decoder_(device_), vic_(device_) {}

    template<class Decode>
    void picture(unsigned width, unsigned height, unsigned type, Decode decode)
    {
        const bool b_picture = type == 3;
        const auto *forward = b_picture ? past_.get() : future_.get();
        const bool changes_extent = type == 1 && forward &&
            (forward->layout.width != width || forward->layout.height != height);
        auto decoded = decode(decoder_, changes_extent ? nullptr : forward, b_picture ? future_.get() : nullptr);
        if (b_picture) {
            write_frame(decoded);
        } else {
            if (future_)
                write_frame(*future_);
            past_ = changes_extent ? nullptr : std::move(future_);
            future_ = std::make_unique<tegra::Mpeg2Decoded>(std::move(decoded));
        }
    }

    void drain(const char *codec)
    {
        if (future_)
            write_frame(*future_);
        std::cerr << codec << " presented " << presented_ << " pictures\n";
    }

private:
    void write_frame(const tegra::Mpeg2Decoded &frame)
    {
        const auto width = frame.layout.width, height = frame.layout.height;
        const tegra::Nv12Layout layout{width, height, (width + 255) & ~255U};
        if (!linear_ || linear_->size() < layout.size())
            linear_ = std::make_shared<tegra::GemBuffer>(device_, layout.size());
        frame.detile(vic_, linear_, layout);
        const auto cpu = linear_->map_cpu();
        for (unsigned row = 0; row < height * 3 / 2; ++row)
            std::cout.write(reinterpret_cast<const char *>(cpu.data() + row * layout.stride), width);
        if (!std::cout)
            throw std::runtime_error("could not write MPEG output");
        ++presented_;
    }

    std::shared_ptr<tegra::DrmDevice> device_;
    tegra::NvdecMpeg2 decoder_;
    tegra::Vic42 vic_;
    std::shared_ptr<tegra::GemBuffer> linear_;
    std::unique_ptr<tegra::Mpeg2Decoded> past_, future_;
    unsigned presented_ = 0;
};

} // namespace tegra::tools
