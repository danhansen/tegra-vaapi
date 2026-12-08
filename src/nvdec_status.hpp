#pragma once

#include "gem.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace tegra {

// Selected words in the C5B0 nvdec_status_s record. The firmware reports
// different picture counters for H.264 and for HEVC/VP9.
struct NvdecStatus {
    std::uint32_t macroblocks, macroblock_errors, cycles, error;
    std::uint32_t intra_blocks, inter_blocks, slice_error;
    bool wrote_record;

    static NvdecStatus read(GemBuffer &backing)
    {
        auto mapping = backing.map_cpu(GemBuffer::CpuAccess::read);
        const auto *buffer = mapping.data();
        const auto word = [buffer](unsigned offset) {
            std::uint32_t value = 0;
            for (unsigned i = 0; i < 4; ++i)
                value |= std::to_integer<std::uint32_t>(buffer[offset + i]) << (8 * i);
            return value;
        };
        constexpr unsigned record_bytes = 56;
        const bool wrote = std::any_of(buffer, buffer + record_bytes,
                                       [](std::byte byte) { return byte != std::byte{0}; });
        const NvdecStatus result{word(0), word(4), word(8), word(12), word(16), word(20), word(52), wrote};
        mapping.finish();
        return result;
    }

    void require_writeback() const
    {
        if (!wrote_record)
            throw std::runtime_error("NVDEC syncpoint reached with an empty picture status");
    }

    bool failed() const { return macroblock_errors || error || slice_error; }
};

}  // namespace tegra
