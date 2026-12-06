#include "nvenc_h264_references.hpp"
#include "nvenc_h264.hpp"

#include "fake_nvdec.hpp"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>


namespace {

void check_b_submission()
{
    tegra::test::FakeDrm fake;
    {
        const auto device = fake.device();
        tegra::Vic42 vic(device);
        tegra::NvencH264 encoder(device);
        const tegra::Nv12Layout source_layout{320, 240, 512};
        const auto source = std::make_shared<tegra::GemBuffer>(device, source_layout.size());
        std::array<std::shared_ptr<tegra::GemBuffer>, 3> surfaces;
        for (auto &surface : surfaces)
            surface = std::make_shared<tegra::GemBuffer>(device,
                tegra::NvencH264::reconstruction_size(tegra::NvencH264::input_layout()));
        tegra::NvencIdrParameters picture;
        picture.headers.max_references = 2;
        picture.headers.default_l0_references = 1;
        picture.ip_period = 3;

        picture.rate = tegra::NvencH264RateControl{tegra::NvencRateMode::cbr, 750000, 750000, 1500000, 24 * 256, 8};
        picture.display_order = 0;
        encoder.encode_idr(vic, source, source_layout, picture, surfaces[0]);
        const auto config = fake.read_binding(0x710, 0xa8);
        const auto rc = fake.read_binding(0x724, 0x40);
        CHECK(config[0xa4] == std::byte{2});
        CHECK(rc[8] == std::byte{28} && rc[0x38] == std::byte{32} && rc[0x3c] == std::byte{80});
        const auto past = fake.binding(0x730).backing_offset;
        picture.display_order = 3;
        encoder.encode_p(vic, source, source_layout, picture, surfaces[1]);
        const auto future = fake.binding(0x730).backing_offset;
        const auto future_coloc = fake.binding(0x72c).backing_offset;
        auto me_write = fake.binding(0x73c).backing_offset;

        for (unsigned poc = 1; poc <= 2; ++poc) {
            picture.display_order = poc;
            const auto packet = encoder.encode_b(vic, source, source_layout, picture, surfaces[2]);
            CHECK(packet.packet[4] == std::byte{1});
            CHECK(fake.method_value(0x704) == poc + 1);
            CHECK(fake.binding(0x400).backing_offset == past);
            CHECK(fake.binding(0x404).backing_offset == future);
            CHECK(fake.binding(0x728).backing_offset == future_coloc);
            CHECK(fake.binding(0x72c).backing_offset != future_coloc);
            CHECK(fake.binding(0x738).backing_offset == me_write);
            me_write = fake.binding(0x73c).backing_offset;
            const auto setup = fake.read_binding(0x710, 0x410);
            CHECK(setup[0x17c] == std::byte{2});
            CHECK(setup[0x17e] == static_cast<std::byte>(poc * 2));
            CHECK(setup[0x1a8] == std::byte{0x84});
            CHECK(setup[0x40c] == std::byte{3});
            CHECK(setup[0xe8] == (poc == 1 ? std::byte{85} : std::byte{171}));
        }
        picture.display_order = 6;
        encoder.encode_p(vic, source, source_layout, picture, surfaces[0]);
        CHECK(fake.binding(0x404).backing_offset == future);
        CHECK(fake.binding(0x728).backing_offset == future_coloc);
        CHECK(fake.binding(0x738).backing_offset == me_write);

        const auto submitted = fake.submits.load();
        picture.display_order = 4;
        try {
            encoder.encode_b(vic, source, source_layout, picture, surfaces[1]);
            std::abort();
        } catch (const std::invalid_argument &) {}
        CHECK(fake.submits == submitted);
        picture.poc_step = 1;
        try {
            encoder.encode_b(vic, source, source_layout, picture, surfaces[2]);
            std::abort();
        } catch (const std::invalid_argument &) {}
        CHECK(fake.submits == submitted);
    }
    CHECK(fake.empty());
}

}  // namespace

int main()
{
    check_b_submission();

    using tegra::NvencH264Reference;
    using tegra::NvencH264ReferenceList;
    using tegra::pack_nvenc_h264_references;

    std::array<std::byte, 0xa8> expected{};
    std::fill_n(expected.begin(), 16, std::byte{0xfe});
    std::fill_n(expected.begin() + 16, 144, std::byte{0xff});
    CHECK(pack_nvenc_h264_references(0, {}, {}) == expected);

    // The existing one-anchor P-picture layout.
    auto p = expected;
    p[0] = std::byte{0};
    p[0x10] = std::byte{1};
    for (unsigned row = 0; row < 8; ++row) {
        p[0x20 + 16 * row] = std::byte{0};
        p[0x21 + 16 * row] = std::byte{1};
        p[0xa0 + row] = std::byte{0xfe};
    }
    CHECK(pack_nvenc_h264_references(1, {NvencH264Reference{0, 0}}, {}) == p);

    // NVIDIA -bf 2, second GOP, first B picture. L0 and L1 share the future anchor.
    auto b = expected;
    b[0] = std::byte{0x0c};
    b[1] = std::byte{0x0e};
    b[8] = std::byte{0x0e};
    b[0x10] = std::byte{1};
    b[0x11] = std::byte{0xfe};
    b[0x18] = std::byte{0xfe};
    b[0x20] = std::byte{85};
    b[0x21] = std::byte{0};
    std::fill_n(b.begin() + 0xa0, 8, std::byte{0xfc});
    b[0xa0] = std::byte{2};
    const NvencH264ReferenceList l0{NvencH264Reference{6, 0}, NvencH264Reference{7, 3}};
    const NvencH264ReferenceList l1{NvencH264Reference{7, 3}};
    CHECK(pack_nvenc_h264_references(1, l0, l1) == b);

    b[0x10] = std::byte{2};
    b[0x11] = std::byte{0xff};
    b[0x18] = std::byte{0xff};
    b[0x20] = std::byte{171};
    CHECK(pack_nvenc_h264_references(2, l0, l1) == b);

    for (const auto bad : {NvencH264Reference{16, 0}, {0, 129}, {7, 2}}) {
        try {
            pack_nvenc_h264_references(0, {bad}, l1);
            std::abort();
        } catch (const std::invalid_argument &) {}
    }
}
