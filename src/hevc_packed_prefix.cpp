#include "hevc_packed_prefix.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <utility>

namespace tegra {
namespace {
constexpr std::array prefix3{std::byte{0}, std::byte{0}, std::byte{1}};
constexpr std::array prefix4{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};

void require(bool condition, const char *message)
{
    if (!condition)
        throw std::invalid_argument(message);
}

std::size_t sei_field(const std::vector<std::byte> &rbsp, std::size_t &offset, std::size_t end)
{
    std::size_t value = 0;
    while (offset < end) {
        const unsigned current = std::to_integer<unsigned>(rbsp[offset++]);
        value += current;
        if (current != 255)
            return value;
    }
    throw std::invalid_argument("truncated packed HEVC SEI header");
}

void validate_sei(const std::vector<std::byte> &rbsp)
{
    require(rbsp.size() > 1 && rbsp.back() == std::byte{0x80}, "missing packed HEVC SEI or trailing bits");
    const auto end = rbsp.size() - 1;
    std::size_t offset = 0;
    while (offset < end) {
        const auto type = sei_field(rbsp, offset, end);
        const auto size = sei_field(rbsp, offset, end);
        require(size <= end - offset, "truncated packed HEVC SEI payload");
        switch (type) {
        case 4: // Registered ITU-T T.35 user data.
            require(size && (rbsp[offset] != std::byte{255} || size >= 2), "invalid packed HEVC T.35 payload");
            break;
        case 137: // Mastering display colour volume.
            require(size == 24, "invalid packed HEVC mastering display payload");
            break;
        case 144: // Content light level information.
            require(size == 4, "invalid packed HEVC content light payload");
            break;
        default:
            throw std::invalid_argument("unsupported packed HEVC SEI type");
        }
        offset += size;
    }
}

}  // namespace

HevcPackedPrefix HevcPackedPrefix::parse(const std::vector<std::byte> &bytes, bool escaped)
{
    require(bytes.size() <= hevc_max_packed_prefix_bytes, "packed HEVC prefix exceeds limit");
    const auto first = std::search(bytes.begin(), bytes.end(), prefix3.begin(), prefix3.end());
    require(first != bytes.end() && std::all_of(bytes.begin(), first, [](std::byte b) { return b == std::byte{0}; }),
            "packed HEVC prefix lacks an Annex B start code");
    HevcPackedPrefix result;
    auto start = first + prefix3.size();
    for (;;) {
        const auto next = escaped ? std::search(start, bytes.end(), prefix3.begin(), prefix3.end()) : bytes.end();
        auto end = next;
        while (end != start && end[-1] == std::byte{0})
            --end;
        require(end - start >= 3, "empty packed HEVC prefix NAL");
        const auto kind = std::to_integer<unsigned>(start[0]) >> 1;
        require((kind == 35 || kind == 39) && !(std::to_integer<unsigned>(start[0]) & 1) &&
                start[1] == std::byte{1}, "expected base-layer HEVC AUD or prefix SEI");
        std::vector<std::byte> rbsp;
        std::vector<std::byte> nal(prefix4.begin(), prefix4.end());
        nal.insert(nal.end(), start, start + 2);
        unsigned zeros = 0;
        for (auto at = start + 2; at != end; ++at) {
            if (zeros == 2 && *at <= std::byte{3}) {
                if (escaped) {
                    require(*at == std::byte{3} && at + 1 != end && at[1] <= std::byte{3},
                            "invalid packed HEVC emulation prevention");
                    nal.push_back(*at++);
                } else {
                    nal.push_back(std::byte{3});
                }
                zeros = 0;
            }
            nal.push_back(*at);
            rbsp.push_back(*at);
            zeros = *at == std::byte{0} ? zeros + 1 : 0;
        }
        if (kind == 35) {
            require(result.aud_.empty() && result.sei_.empty() && rbsp.size() == 1, "invalid or out-of-order HEVC AUD");
            const unsigned payload = std::to_integer<unsigned>(rbsp[0]);
            require((payload & 31) == 16 && (payload >> 5) <= 2, "invalid packed HEVC AUD picture type");
            result.aud_ = std::move(nal);
            result.aud_picture_type_ = payload >> 5;
        } else {
            validate_sei(rbsp);
            result.sei_.insert(result.sei_.end(), nal.begin(), nal.end());
        }
        require(result.aud_.size() + result.sei_.size() <= hevc_max_packed_prefix_bytes, "packed HEVC prefix exceeds limit");
        if (next == bytes.end())
            break;
        start = next + prefix3.size();
    }
    return result;
}

void HevcPackedPrefix::append(HevcPackedPrefix incoming)
{
    require(incoming.aud_.empty() || (aud_.empty() && sei_.empty()), "misordered packed HEVC AUD");
    require(aud_.size() + sei_.size() + incoming.aud_.size() + incoming.sei_.size() <= hevc_max_packed_prefix_bytes,
            "packed HEVC prefix exceeds limit");
    sei_.insert(sei_.end(), incoming.sei_.begin(), incoming.sei_.end());
    if (!incoming.aud_.empty()) {
        aud_ = std::move(incoming.aud_);
        aud_picture_type_ = incoming.aud_picture_type_;
    }
}

}  // namespace tegra
