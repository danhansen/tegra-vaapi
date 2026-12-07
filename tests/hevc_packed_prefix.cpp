#include "hevc_packed_prefix.hpp"

#include <cstdlib>
#include <initializer_list>
#include <stdexcept>

using namespace tegra;

#define CHECK(x) do { if (!(x)) std::abort(); } while (0)

static std::vector<std::byte> bytes(std::initializer_list<unsigned> values)
{
    std::vector<std::byte> output;
    for (const auto value : values)
        output.push_back(static_cast<std::byte>(value));
    return output;
}

static void reject(const std::vector<std::byte> &data)
{
    try {
        HevcPackedPrefix::parse(data, true);
        CHECK(false);
    } catch (const std::invalid_argument &) {
    }
}

int main()
{
    const auto packed = bytes({0, 0, 1, 70, 1, 48, 0, 0, 1, 78, 1, 144, 4, 3, 232, 1, 144, 128});
    const auto decoded = HevcPackedPrefix::parse(packed, true);
    CHECK(decoded.permits_picture_type(1) && !decoded.permits_picture_type(2));
    CHECK(decoded.aud() == bytes({0, 0, 0, 1, 70, 1, 48}));
    CHECK(decoded.sei() == bytes({0, 0, 0, 1, 78, 1, 144, 4, 3, 232, 1, 144, 128}));

    const auto rbsp = bytes({0, 0, 1, 78, 1, 4, 4, 181, 0, 0, 1, 128});
    const auto t35 = HevcPackedPrefix::parse(rbsp, false);
    CHECK(t35.sei() == bytes({0, 0, 0, 1, 78, 1, 4, 4, 181, 0, 0, 3, 1, 128}));
    CHECK(HevcPackedPrefix::parse(t35.sei(), true).sei() == t35.sei());

    reject(bytes({0, 0, 1, 64, 1, 128})); // VPS is outside the prefix contract.
    reject(bytes({0, 0, 1, 70, 1, 16, 0, 0, 1, 70, 1, 16})); // Duplicate AUD.
    reject(bytes({0, 0, 1, 78, 2, 144, 4, 3, 232, 1, 144, 128})); // Temporal layer.
    reject(bytes({0, 0, 1, 78, 1, 144, 5, 3, 232, 1, 144, 128})); // Truncated SEI.
    reject(bytes({0, 0, 1, 78, 1, 144, 4, 3, 232, 1, 144, 129})); // Invalid RBSP tail.
    reject(bytes({0, 0, 1, 78, 1, 4, 1, 255, 128})); // Incomplete T.35 country code.
    reject(rbsp); // Unescaped start-code pattern in an escaped input.
}
