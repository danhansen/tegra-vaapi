#include "h264_packed.hpp"

#include <cstdio>
#include <stdexcept>

namespace {
void require(bool condition)
{
    if (!condition)
        throw std::runtime_error("packed H.264 parameter-set check failed");
}

template<class F>
void rejects(F run)
{
    try {
        run();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("invalid packed H.264 input was accepted");
}
}

int main()
{
    using namespace tegra;
    try {
        H264Headers main{854, 480, 30, 8, 8, 1, 1};
        main.vui = H264Vui{true, true, true, true, true, 255, 4, 3, 1, 48, 15, 15};
        for (const unsigned profile : {66U, 77U, 100U}) {
            auto expected = main;
            expected.profile_idc = profile;
            expected.transform8x8 = profile == 100;
            const auto original = h264_headers(expected);
            const auto packed = split_h264_packed_headers(original, true);
            require(!packed.sps.empty() && !packed.pps.empty());
            require(h264_headers(expected, packed) == original);
            require(h264_headers(expected, {packed.sps, {}}) == original);
            require(h264_headers(expected, {{}, packed.pps}) == original);

            auto wrong = expected;
            wrong.width -= 2;
            rejects([&] { h264_headers(wrong, packed); });
            wrong = expected;
            wrong.initial_qp -= 1;
            rejects([&] { h264_headers(wrong, packed); });

            auto baseline_constraint = packed;
            if (expected.baseline())
                baseline_constraint.sps[6] &= std::byte{0xbf};
            else
                baseline_constraint.sps[6] |= std::byte{0x80};
            rejects([&] { h264_headers(expected, baseline_constraint); });

            if (expected.baseline()) {
                const auto cabac = split_h264_packed_headers(h264_headers(main), true);
                rejects([&] { h264_headers(expected, {packed.sps, cabac.pps}); });
            }

            auto truncated = packed;
            truncated.sps.pop_back();
            rejects([&] { h264_headers(expected, truncated); });
            auto duplicate = packed.sps;
            duplicate.insert(duplicate.end(), packed.sps.begin(), packed.sps.end());
            rejects([&] { split_h264_packed_headers(duplicate, true); });
        }
        auto high = main;
        high.profile_idc = 100;
        high.transform8x8 = true;
        const auto ordinary = split_h264_packed_headers(h264_headers(high), true);
        auto constrained = high;
        constrained.constrained_high = true;
        const auto flagged = split_h264_packed_headers(h264_headers(constrained), true);
        require(flagged.sps[6] == std::byte{0x0c} && flagged.pps == ordinary.pps);
        require(h264_headers(high, flagged) == h264_headers(constrained));
        rejects([&] { h264_headers(constrained, ordinary); });
        main.constrained_high = true;
        rejects([&] { h264_headers(main); });

        using B = std::byte;
        const std::vector<B> raw{B{0}, B{0}, B{0}, B{0}, B{1}, B{0x67}, B{0x12}, B{0}, B{0}, B{1}, B{0x80}};
        const std::vector<B> normalized{B{0}, B{0}, B{0}, B{1}, B{0x67}, B{0x12}, B{0}, B{0}, B{3}, B{1}, B{0x80}};
        require(split_h264_packed_headers(raw, false).sps == normalized);
        rejects([&] { split_h264_packed_headers(raw, true); });

        const std::vector<B> aud{B{0}, B{0}, B{0}, B{1}, B{0x09}, B{0xf0}};
        const std::vector<B> sei{B{0}, B{0}, B{0}, B{1}, B{0x06}, B{0x80}};
        auto prefix = aud;
        prefix.insert(prefix.end(), sei.begin(), sei.end());
        const auto parsed = split_h264_packed_prefix(prefix, true);
        require(parsed.aud == aud && parsed.sei == sei);
        auto wrong_order = sei;
        wrong_order.insert(wrong_order.end(), aud.begin(), aud.end());
        rejects([&] { split_h264_packed_prefix(wrong_order, true); });
        const std::vector<B> slice{B{0}, B{0}, B{1}, B{0x65}, B{0x80}};
        rejects([&] { split_h264_packed_prefix(slice, true); });
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
