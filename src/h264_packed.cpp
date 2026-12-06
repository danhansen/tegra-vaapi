#include "h264_packed.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>

namespace tegra {
namespace {
constexpr std::array prefix3{std::byte{0}, std::byte{0}, std::byte{1}};
constexpr std::array prefix4{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};

void require(bool condition, const char *field)
{
    if (!condition)
        throw std::invalid_argument(field);
}

class RbspReader {
public:
    explicit RbspReader(const std::vector<std::byte> &nal)
    {
        require(nal.size() > prefix4.size() + 1, "empty H.264 parameter set");
        unsigned zeros = 0;
        for (auto i = prefix4.size() + 1; i < nal.size(); ++i) {
            const auto byte = std::to_integer<unsigned>(nal[i]);
            if (zeros == 2 && byte == 3) {
                require(i + 1 < nal.size() && nal[i + 1] <= std::byte{3}, "invalid H.264 escape byte");
                zeros = 0;
                continue;
            }
            require(zeros < 2 || byte > 2, "missing H.264 emulation prevention");
            data_.push_back(byte);
            zeros = byte == 0 ? zeros + 1 : 0;
        }
    }

    std::uint32_t read(unsigned n)
    {
        require(n <= 32 && n <= data_.size() * 8 - cursor_, "truncated packed H.264 parameter set");
        std::uint32_t value = 0;
        while (n--)
            value = (value << 1) | bit_at(cursor_++);
        return value;
    }

    unsigned ue(unsigned limit = 16)
    {
        unsigned count = 0;
        while (!read(1))
            require(++count <= limit, "packed H.264 Exp-Golomb value out of range");
        return (1U << count) - 1 + read(count);
    }

    int se()
    {
        const auto code = ue();
        return code & 1 ? static_cast<int>((code + 1) / 2) : -static_cast<int>(code / 2);
    }

    bool more_rbsp() const
    {
        const auto end = data_.size() * 8;
        if (cursor_ >= end || !bit_at(cursor_))
            return true;
        for (auto at = cursor_ + 1; at < end; ++at)
            if (bit_at(at))
                return true;
        return false;
    }

    void end()
    {
        const auto remaining = data_.size() * 8 - cursor_;
        require(remaining && remaining <= 8 && read(remaining) == (1U << (remaining - 1)),
                "invalid packed H.264 RBSP trailing bits");
    }

private:
    unsigned bit_at(std::size_t position) const
    {
        return (data_[position / 8] >> (7 - position % 8)) & 1;
    }
    std::vector<unsigned char> data_;
    std::size_t cursor_ = 0;
};

void read_nal_hrd(RbspReader &bits, const H264Headers &headers)
{
    require(headers.packed_nal_hrd && bits.ue() == 0, "unsupported packed H.264 NAL HRD");
    const auto &expected = *headers.packed_nal_hrd;
    const auto bitrate_unit = 1ULL << (bits.read(4) + 6);
    const auto buffer_unit = 1ULL << (bits.read(4) + 4);
    const auto bitrate = (std::uint64_t(bits.ue(31)) + 1) * bitrate_unit;
    const auto buffer = (std::uint64_t(bits.ue(31)) + 1) * buffer_unit;
    require(bitrate <= expected.peak_bps && expected.peak_bps - bitrate < bitrate_unit &&
            buffer <= expected.buffer_bits && expected.buffer_bits - buffer < buffer_unit,
            "packed H.264 HRD disagrees with VA rate control");
    require(!bits.read(1), "packed H.264 HRD filler mode is unsupported");
    bits.read(20); // Delay and time-offset field lengths.
}

void read_vui(RbspReader &bits, H264Headers &headers)
{
    H264Vui parsed;
    parsed.aspect = bits.read(1);
    if (parsed.aspect) {
        parsed.aspect_idc = bits.read(8);
        require(parsed.aspect_idc <= 16 || parsed.aspect_idc == 255, "reserved packed H.264 SAR");
        if (parsed.aspect_idc == 255) {
            parsed.sar_width = bits.read(16);
            parsed.sar_height = bits.read(16);
            require(parsed.sar_width && parsed.sar_height, "invalid packed H.264 SAR");
        }
    }
    if (bits.read(1))
        bits.read(1); // Overscan appropriate.
    if (bits.read(1)) {
        bits.read(4); // Video format and full-range flag.
        if (bits.read(1))
            bits.read(24); // Colour description.
    }
    if (bits.read(1)) {
        require(bits.ue() <= 5 && bits.ue() <= 5, "invalid packed H.264 chroma locations");
    }
    parsed.timing = bits.read(1);
    if (parsed.timing) {
        parsed.tick = bits.read(32);
        parsed.scale = bits.read(32);
        parsed.fixed_rate = bits.read(1);
        require(parsed.tick && parsed.scale, "invalid packed H.264 timing");
        if (headers.vui && headers.vui->timing)
            require(std::uint64_t(parsed.tick) * headers.vui->scale ==
                    std::uint64_t(parsed.scale) * headers.vui->tick, "packed H.264 timing differs from VA parameters");
    }
    const bool nal_hrd = bits.read(1);
    if (nal_hrd)
        read_nal_hrd(bits, headers);
    require(!bits.read(1), "packed H.264 VCL HRD is unsupported");
    if (nal_hrd)
        bits.read(1); // Low-delay HRD flag.
    bits.read(1); // pic_struct_present_flag.
    if (bits.read(1)) {
        bits.read(1); // Motion vectors over picture boundaries.
        require(bits.ue() <= 16 && bits.ue() <= 16, "invalid packed H.264 bitstream denominators");
        require(bits.ue() <= 16 && bits.ue() <= 16, "invalid packed H.264 motion-vector limits");
        const auto reorder = bits.ue();
        require(reorder <= headers.reorder_frames, "packed H.264 reordering exceeds the VA sequence");
        const auto dpb = bits.ue();
        require(dpb >= headers.max_references && dpb >= reorder && dpb <= 16, "invalid packed H.264 DPB size");
        // The level check must cover the buffering actually declared by SPS VUI.
        headers.max_references = dpb;
    }
    if (parsed.timing)
        headers.vui = parsed;
}

void validate_sps(const std::vector<std::byte> &nal, H264Headers expected)
{
    RbspReader bits(nal);
    require(bits.read(8) == expected.profile_idc, "packed H.264 SPS profile differs from VA");
    const auto constraints = bits.read(8);
    // Baseline/Extended exclude CABAC. Constraint set 3 can select
    // Level 1b or an intra-only profile, neither of which this path uses.
    const auto forbidden = 0xb3U | (expected.transform8x8 ? 0x40U : 0U);
    if (expected.baseline()) {
        require((constraints & 0x40) && !(constraints & 0x13), "expected packed Constrained Baseline SPS");
    } else {
        require(!(constraints & forbidden), "unsupported packed H.264 SPS constraints");
    }
    if (expected.constrained_high)
        require((constraints & 0x0c) == 0x0c, "packed H.264 SPS omits Constrained High flags");
    require(bits.read(8) == expected.level && bits.ue() == 0, "packed H.264 SPS level or ID differs from VA");
    if (expected.extended_syntax()) {
        require(bits.ue() == (expected.lossless_444() ? 3U : 1U),
                "unsupported packed H.264 chroma format");
        if (expected.lossless_444())
            require(bits.read(1) == 0, "unsupported packed H.264 separate colour planes");
        require(bits.ue() == 0 && bits.ue() == 0 && bits.read(1) == unsigned(expected.lossless_444()) &&
                bits.read(1) == 0, "unsupported packed H.264 bit depth, transform bypass or scaling matrix");
    }
    require(bits.ue() + 4 == expected.frame_number_bits && bits.ue() == expected.poc_type,
            "packed H.264 frame or POC syntax differs from VA");
    if (expected.poc_type == 0)
        require(bits.ue() + 4 == expected.poc_bits, "packed H.264 POC length differs from VA");
    const auto coded_width = (expected.width + 15) & ~15U;
    const auto coded_height = (expected.height + 15) & ~15U;
    require(bits.ue() == expected.max_references && bits.read(1) == 0, "unsupported packed H.264 reference count or gaps");
    require((bits.ue() + 1) * 16 == coded_width && (bits.ue() + 1) * 16 == coded_height &&
            bits.read(1) == 1, "packed H.264 coded extent or scan differs from VA");
    bits.read(1); // direct_8x8_inference_flag, immaterial for I/P.
    unsigned right = 0, bottom = 0;
    if (bits.read(1)) {
        require(!bits.ue(), "unsupported packed H.264 left crop");
        right = bits.ue();
        require(!bits.ue(), "unsupported packed H.264 top crop");
        bottom = bits.ue();
    }
    require(right * expected.crop_unit() == coded_width - expected.width &&
            bottom * expected.crop_unit() == coded_height - expected.height,
            "packed H.264 crop differs from VA");
    if (bits.read(1))
        read_vui(bits, expected);
    bits.end();
    validate_h264_headers(expected);
}

void validate_pps(const std::vector<std::byte> &nal, const H264Headers &expected)
{
    RbspReader bits(nal);
    require(bits.ue() == 0 && bits.ue() == 0 && bits.read(2) == (expected.cabac() ? 2U : 0U) && bits.ue() == 0,
            "unsupported packed H.264 PPS IDs, entropy coding, POC or slice groups");
    require(bits.ue() + 1 == expected.default_l0_references && bits.ue() == 0 && bits.read(3) == 0,
            "unsupported packed H.264 PPS reference lists or weighting");
    require(bits.se() + 26 == static_cast<int>(expected.initial_qp) && bits.se() == 0 && bits.se() == 0,
            "packed H.264 QP differs from VA");
    require(bits.read(1) == unsigned(expected.deblocking) && bits.read(2) == 0,
            "packed H.264 filtering or redundant picture syntax differs from VA");
    if (bits.more_rbsp())
        require(expected.extended_syntax() && bits.read(1) == unsigned(expected.transform8x8) &&
                bits.read(1) == 0 && bits.se() == 0, "unsupported packed H.264 High PPS extension");
    else
        require(!expected.transform8x8, "missing packed H.264 8x8 transform flag");
    bits.end();
}
template<class Consume>
void packed_nals(const std::vector<std::byte> &bytes, bool escaped, Consume consume)
{
    require(bytes.size() <= 8192, "packed H.264 header exceeds limit");
    const auto it = std::search(bytes.begin(), bytes.end(), prefix3.begin(), prefix3.end());
    require(it != bytes.end() && std::all_of(bytes.begin(), it, [](std::byte b) { return b == std::byte{0}; }),
            "packed H.264 header lacks an Annex B start code");
    auto start = it + prefix3.size();
    for (;;) {
        const auto next = escaped ? std::search(start, bytes.end(), prefix3.begin(), prefix3.end()) : bytes.end();
        auto end = next;
        while (end != start && end[-1] == std::byte{0})
            --end;
        require(end - start >= 2, "empty packed H.264 NAL");
        const auto header = std::to_integer<unsigned>(*start);
        require(!(header & 128), "invalid packed H.264 NAL header");
        std::vector<std::byte> nal(prefix4.begin(), prefix4.end());
        nal.push_back(*start++);
        unsigned zeros = 0;
        for (auto i = start; i != end; ++i) {
            if (!escaped && zeros == 2 && *i <= std::byte{3}) {
                nal.push_back(std::byte{3});
                zeros = 0;
            }
            nal.push_back(*i);
            zeros = *i == std::byte{0} ? zeros + 1 : 0;
        }
        consume(header, std::move(nal));
        if (next == bytes.end())
            break;
        start = next + prefix3.size();
    }
}

}  // namespace

H264PackedHeaders split_h264_packed_headers(const std::vector<std::byte> &bytes, bool escaped)
{
    H264PackedHeaders result;
    packed_nals(bytes, escaped, [&](unsigned header, std::vector<std::byte> nal) {
        const auto kind = header & 31;
        require((kind == 7 || kind == 8) && (header & 96), "expected packed H.264 SPS or PPS");
        auto &target = kind == 7 ? result.sps : result.pps;
        require(target.empty(), "duplicate packed H.264 parameter set");
        target = std::move(nal);
    });
    return result;
}

H264PackedPrefix split_h264_packed_prefix(const std::vector<std::byte> &bytes, bool escaped)
{
    H264PackedPrefix result;
    packed_nals(bytes, escaped, [&](unsigned header, std::vector<std::byte> nal) {
        const auto kind = header & 31;
        require((kind == 6 || kind == 9) && !(header & 96), "expected packed H.264 SEI or AUD");
        if (kind == 9) {
            require(result.aud.empty() && result.sei.empty(), "misordered packed H.264 AUD");
            result.aud = std::move(nal);
        } else {
            result.sei.insert(result.sei.end(), nal.begin(), nal.end());
        }
    });
    return result;
}

std::vector<std::byte> h264_headers(const H264Headers &headers, const H264PackedHeaders &packed)
{
    auto generated = h264_headers(headers);
    if (packed.sps.empty() && packed.pps.empty())
        return generated;
    auto fallback = split_h264_packed_headers(generated, true);
    if (!packed.sps.empty()) {
        validate_sps(packed.sps, headers);
        fallback.sps = packed.sps;
    }
    if (!packed.pps.empty()) {
        validate_pps(packed.pps, headers);
        fallback.pps = packed.pps;
    }
    fallback.sps.insert(fallback.sps.end(), fallback.pps.begin(), fallback.pps.end());
    return std::move(fallback.sps);
}

}  // namespace tegra
