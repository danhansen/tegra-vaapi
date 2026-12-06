#pragma once

#include "vp8_header.hpp"

namespace tegra {

// The probability seed occupies only the start of the writable firmware
// workspace. Later bytes are available to the VP8 microcode.
inline constexpr unsigned nvdec_vp8_probability_bytes = 0x4b00;
using Vp8ProbabilitySeed = std::array<std::byte, 0x4cc>;
using Vp8FirmwareSetup = std::array<std::byte, 0xc0>;

Vp8ProbabilitySeed vp8_xavier_probability_seed();
unsigned vp8_history_bytes(unsigned coded_width);
Vp8FirmwareSetup vp8_xavier_picture_setup(const Vp8Frame &frame, std::size_t packet_bytes,
                                         unsigned pitch_bytes);

}  // namespace tegra
