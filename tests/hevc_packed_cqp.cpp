#include "hevc_cqp_fixtures.hpp"
#include "hevc_slice.hpp"
#include "hevc_packed_prefix.hpp"

#include <cstdlib>
#include <cstdio>
#include <stdexcept>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

namespace {
using namespace tegra::test::hevc_cqp;

// Earlier incompatible VBR capture.
const unsigned char other_mode[] = {
    0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x02, 0x20,
    0x00, 0x00, 0x03, 0x00, 0xb0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
    0x3c, 0x35, 0x03, 0x00, 0x00, 0x03, 0x00, 0x01, 0x00, 0x00, 0x03, 0x00,
    0x18, 0xe8, 0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x02, 0x20, 0x00,
    0x00, 0x03, 0x00, 0xb0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x3c,
    0xa0, 0x0b, 0x08, 0x04, 0x04, 0xd8, 0x93, 0x5b, 0x90, 0x84, 0x68, 0xc0,
    0x5a, 0x02, 0x00, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x03, 0x00, 0x31,
    0xaf, 0x84, 0x02, 0x08, 0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc0, 0x62,
    0x16, 0x04, 0x48,
};

void reject(const std::vector<std::byte> &headers)
{
    try {
        tegra::parse_hevc_cqp_client_headers(headers);
        CHECK(false);
    } catch (const std::invalid_argument &) {
    }
}

}  // namespace

int main()
{
    for (auto headers : {bytes(main_headers), bytes(main10)}) {
        const auto packed = tegra::parse_hevc_cqp_client_headers(headers);
        CHECK(packed.annex_b == headers);
        CHECK(packed.width == 864 && packed.height == 480);
        CHECK(packed.visible_width == 854 && packed.visible_height == 480);
        CHECK(packed.depth == (headers == bytes(main_headers) ? 8U : 10U));
        CHECK(packed.level == 90 && packed.poc_bits == 12 && packed.initial_qp == 24);
        headers.pop_back();
        reject(headers);
    }
    const unsigned char aud_bytes[] = {0, 0, 1, 70, 1, 16};
    auto with_aud = bytes(aud_bytes);
    const auto expected = bytes(main_headers);
    with_aud.insert(with_aud.end(), expected.begin(), expected.end());
    tegra::HevcPackedPrefix prefix;
    const auto separated = tegra::parse_hevc_cqp_client_headers(with_aud, &prefix);
    CHECK(separated.annex_b == expected && prefix.aud().size() == 7);
    reject(bytes(other_mode));
    auto duplicate = bytes(main_headers);
    const auto more = bytes(main_headers);
    duplicate.insert(duplicate.end(), more.begin(), more.end());
    reject(duplicate);
}
