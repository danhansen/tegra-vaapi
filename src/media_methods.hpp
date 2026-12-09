#pragma once

#include "drm.hpp"

namespace tegra::media {

// Host1x sends the method index followed by a literal or a relocated address.
constexpr std::uint32_t method_write = 0x10100002;

inline void write_method(Gather &gather, unsigned reg, unsigned value)
{
    gather.append(method_write);
    gather.append(reg / 4);
    gather.append(value);
}

inline void bind(Gather &gather, unsigned reg, BufferRange range, unsigned flags = 0)
{
    gather.append(method_write);
    gather.append(reg / 4);
    gather.address(0, range, 8, flags);
}

}  // namespace tegra::media
