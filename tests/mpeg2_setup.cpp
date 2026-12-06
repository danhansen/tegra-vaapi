#include "nvdec_mpeg2_setup.hpp"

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
    const std::array first{byte{0}, byte{0}, byte{1}, byte{1}, byte{0x2b}};
    const std::array second{byte{0}, byte{0}, byte{1}, byte{2}, byte{0x34}, byte{0x11}};
    const auto stream = mpeg2_slice_stream({{first.data(), first.size()}, {second.data(), second.size()}});
    CHECK(stream.offsets == (std::vector<uint32_t>{0, 5}));
    CHECK(stream.bytes.size() == 27);
    CHECK(stream.bytes[14] == byte{0xb7} && stream.bytes[22] == byte{0xb7});

    Mpeg2Matrix scan{};
    for (unsigned i = 0; i < scan.size(); ++i)
        scan[i] = i + 1;
    Mpeg2Picture picture;
    picture.width = 320;
    picture.height = 240;
    picture.type = 3;
    picture.f_code = {1, 2, 3, 4};
    picture.intra = mpeg2_matrix_to_raster(scan);
    picture.non_intra.fill(16);
    const auto setup = mpeg2_progressive_setup(picture, stream, 320);
    CHECK(setup[0x48] == byte{27} && setup[0x4c] == byte{2} && setup[0x59] == byte{3});
    CHECK(setup[0xa8] == byte{1} && setup[0xa9] == byte{2} &&
          setup[0xb0] == byte{3} && setup[0xaa] == byte{6});
    CHECK(setup[0xe8] == byte{16} && setup[0x128] == byte{0});

    rejects([&] { mpeg2_slice_stream({{first.data(), 4}}); });
    const std::array two_codes{byte{0}, byte{0}, byte{1}, byte{1}, byte{0x22},
                                byte{0}, byte{0}, byte{1}, byte{2}, byte{0x22}};
    rejects([&] { mpeg2_slice_stream({{two_codes.data(), two_codes.size()}}); });
    auto broken = stream;
    broken.offsets[1] = 3;
    rejects([&] { mpeg2_progressive_setup(picture, broken, 320); });
    broken = stream;
    broken.bytes.back() = byte{1};
    rejects([&] { mpeg2_progressive_setup(picture, broken, 320); });
    rejects([&] { mpeg2_progressive_setup(picture, stream, 319); });

    auto mpeg1 = picture;
    mpeg1.version = MpegVersion::mpeg1;
    mpeg1.f_code = {2, 2, 3, 3};
    mpeg1.full_pel = {true, true};
    const auto old_setup = mpeg2_progressive_setup(mpeg1, stream, 320);
    CHECK(old_setup[0xa0] == byte{1} && old_setup[0xa4] == byte{1});
    CHECK(old_setup[0x60] == byte{2} && old_setup[0x63] == byte{3});
    mpeg1.f_code[2] = 0;
    rejects([&] { mpeg2_progressive_setup(mpeg1, stream, 320); });
    mpeg1.version = MpegVersion::mpeg2;
    mpeg1.f_code[2] = 3;
    rejects([&] { mpeg2_progressive_setup(mpeg1, stream, 320); });
}
