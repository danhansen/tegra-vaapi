#pragma once

#include "nvjpg_encode_setup.hpp"
#include "vic.hpp"

namespace tegra {

class NvjpgEncoder {
public:
    explicit NvjpgEncoder(std::shared_ptr<const DrmDevice> device) : device_(std::move(device)) {}

    std::vector<std::byte> encode(std::shared_ptr<GemBuffer> input, Nv12Layout source, unsigned quality);
    std::vector<std::byte> encode(std::shared_ptr<GemBuffer> input, Nv12Layout source,
                                  const JpegQuantization &quant, std::vector<std::byte> header, bool private_input = false);

private:
    std::shared_ptr<const DrmDevice> device_;
};

} // namespace tegra
