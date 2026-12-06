#include "nvdec_vp8_setup.hpp"

#include <cstdlib>

#define CHECK(expr) do { if (!(expr)) std::abort(); } while (false)

int main()
{
    using namespace tegra;
    using Ref = Vp8Reference;
    Vp8Frame frame;
    frame.copy_golden = Vp8Copy::other;
    frame.copy_alternate = Vp8Copy::other;
    CHECK(next_vp8_references(frame) == (std::array{Ref::golden, Ref::golden, Ref::last}));
    frame.copy_alternate = Vp8Copy::last;
    CHECK(next_vp8_references(frame) == (std::array{Ref::last, Ref::last, Ref::last}));
    frame.copy_alternate = Vp8Copy::keep;
    frame.refresh_alternate = true;
    frame.refresh_last = true;
    CHECK(next_vp8_references(frame) == (std::array{Ref::alternate, Ref::current, Ref::current}));
    frame.copy_golden = Vp8Copy::keep;
    frame.copy_alternate = Vp8Copy::other;
    frame.refresh_alternate = false;
    frame.refresh_golden = true;
    CHECK(next_vp8_references(frame) == (std::array{Ref::current, Ref::golden, Ref::current}));

    const auto seed = vp8_xavier_probability_seed();
    CHECK(seed.size() == 0x4cc && nvdec_vp8_probability_bytes == 0x4b00);
    for (unsigned row = 0; row < 96; ++row) {
        for (unsigned coefficient = 0; coefficient < 11; ++coefficient)
            CHECK(seed[12 * row + coefficient] != std::byte{0});
        CHECK(seed[12 * row + 11] == std::byte{0});
    }
    CHECK(seed[0x480] == std::byte{112} && seed[0x484] == std::byte{162});
    CHECK(seed[0x487] == std::byte{0} && seed[0x49b] == std::byte{0} && seed[0x4af] == std::byte{0});
    CHECK(vp8_history_bytes(1280) == 40960 && vp8_history_bytes(854) == 27648);
}
