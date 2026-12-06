#include "nvdec_mpeg4_setup.hpp"

#include <cstdlib>
#include <stdexcept>

#define CHECK(expr) do { if (!(expr)) std::abort(); } while (false)

namespace {
template<class F> void rejects(F test)
{
    try {
        test();
    } catch (const std::invalid_argument &) {
        return;
    }
    std::abort();
}
}

int main()
{
    using namespace tegra;
    using std::byte;
    const std::array input{byte{0}, byte{0}, byte{1}, byte{0xb6}, byte{0x22}};
    const auto stream = mpeg4_vop_stream(input.data(), input.size());
    CHECK(stream.size() == 21 && stream[8] == byte{0xb1} && stream[16] == byte{0xb1});
    rejects([&] { mpeg4_vop_stream(input.data(), 4); });
    auto wrong = input;
    wrong[3] = byte{0x20};
    rejects([&] { mpeg4_vop_stream(wrong.data(), wrong.size()); });

    Mpeg4Picture picture;
    picture.width = 320;
    picture.height = 240;
    picture.time_bits = 5;
    picture.type = 2;
    picture.reference_distance = 3;
    picture.past_distance = 2;
    picture.backward_code = 2;
    picture.intra.fill(16);
    picture.non_intra.fill(17);
    const auto setup = mpeg4_picture_setup(picture, stream.size(), 320);
    CHECK(setup[0x48] == byte{21} && setup[0x5c] == byte{5} && setup[0x5e] == byte{12});
    CHECK(setup[0x88] == byte{37});
    CHECK(setup[0x8c] == byte{3} && setup[0x90] == byte{3} &&
          setup[0x94] == byte{2} && setup[0x98] == byte{2});
    CHECK(setup[0xa2] == byte{2} && setup[0xa9] == byte{2});
    CHECK(setup[0xb0] == byte{16} && setup[0xf0] == byte{17});
    picture.past_distance = 3;
    rejects([&] { mpeg4_picture_setup(picture, stream.size(), 320); });

    Mpeg4FieldTiming timing;
    picture.interlaced = true;
    picture.top_field_first = true;
    picture.alternate_scan = true;
    picture.time_resolution = 24000;
    picture.time_bits = 15;
    picture.reference_distance = 3003;
    picture.past_distance = 1001;
    const auto first = mpeg4_picture_setup(timing.normalize(picture), stream.size(), 320);
    CHECK(first[0x8c] == byte{3} && first[0x90] == byte{3} &&
          first[0x94] == byte{1} && first[0x98] == byte{1});
    CHECK(first[0xa4] == byte{1} && first[0xab] == byte{1} && first[0xac] == byte{1});
    picture.reference_distance = 4004;
    picture.past_distance = 2002;
    const auto next = timing.normalize(picture);
    CHECK(next.reference_distance == 4 && next.past_distance == 2);
    ++picture.past_distance;
    rejects([&] { timing.normalize(picture); });
    picture.time_resolution = 24;
    picture.reference_distance = 3;
    picture.past_distance = 1;
    CHECK(timing.normalize(picture).past_distance == 1);
}
