#include "fake_nvdec.hpp"
#include "nvdec_mpeg2.hpp"

#include <stdexcept>

namespace {
template<class Error, class F> void rejects(F decode)
{
    try {
        decode();
    } catch (const Error &) {
        return;
    }
    std::abort();
}
}

int main()
{
    using namespace tegra;
    using namespace tegra::test;
    constexpr auto current = 0x430, forward = 0x434, backward = 0x438;
    constexpr std::array slice{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{1}, std::byte{0x22}};
    const auto stream = mpeg2_slice_stream({{slice.data(), slice.size()}});
    Mpeg2Picture picture;
    picture.width = 320;
    picture.height = 240;
    picture.type = 1;
    picture.f_code = {3, 3, 3, 3};
    picture.intra.fill(16);
    picture.non_intra.fill(16);

    FakeDrm fake;
    {
        const auto device = fake.device();
        NvdecMpeg2 decoder(device), other(device);
        auto p = picture, b = picture;
        p.type = 2;
        b.type = 3;

        rejects<std::invalid_argument>([&] { decoder.decode(p, stream); });
        const auto first = decoder.decode(picture, stream);
        const auto first_map = fake.binding(current).mapping;
        CHECK(fake.binding(forward).mapping == first_map && fake.binding(backward).mapping == first_map);
        CHECK(fake.method_value(0x400) == 0x2051 && fake.method_value(0x200) == 1);
        CHECK(fake.binding(0x404).permissions == DRM_TEGRA_CHANNEL_MAP_READ);
        CHECK(fake.binding(0x408).permissions == DRM_TEGRA_CHANNEL_MAP_READ);
        CHECK(fake.binding(0x410).permissions == DRM_TEGRA_CHANNEL_MAP_READ_WRITE);
        CHECK(fake.binding(0x420).permissions == DRM_TEGRA_CHANNEL_MAP_READ_WRITE);
        CHECK(fake.binding(0x424).permissions == DRM_TEGRA_CHANNEL_MAP_READ_WRITE);
        for (auto slot : {current, forward, backward}) {
            CHECK(fake.binding(slot).flags == DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT);
            CHECK(fake.binding(slot + 0x44).flags == DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT);
            CHECK(fake.binding(slot + 0x44).offset == 131072);
        }
        CHECK(fake.read_binding(0x408, stream.bytes.size()) == stream.bytes);
        CHECK(first.layout.block_height == 4 && first.layout.uv_offset == 131072);

        const auto future = decoder.decode(p, stream, &first);
        const auto future_map = fake.binding(current).mapping;
        CHECK(fake.binding(forward).mapping == first_map && fake.binding(backward).mapping == first_map);
        const auto open_gop = decoder.decode(picture, stream, &future);
        const auto new_intra_map = fake.binding(current).mapping;
        CHECK(fake.binding(forward).mapping == future_map && fake.binding(backward).mapping == future_map);
        CHECK(new_intra_map != future_map && new_intra_map != first_map);
        const auto non_anchor = decoder.decode(b, stream, &future, &open_gop);
        CHECK(fake.binding(forward).mapping == future_map && fake.binding(backward).mapping == new_intra_map);
        rejects<std::invalid_argument>([&] { decoder.decode(p, stream, &non_anchor); });
        auto out_of_range_slice = stream;
        out_of_range_slice.bytes[3] = std::byte{17};
        rejects<std::invalid_argument>([&] { decoder.decode(picture, out_of_range_slice); });
        rejects<std::invalid_argument>([&] { other.decode(picture, stream, &first); });
        CHECK(fake.nvdec_submits == 4);

        fake.outcome = Outcome::macroblock_error;
        rejects<std::runtime_error>([&] { decoder.decode(p, stream, &open_gop); });
        CHECK(!open_gop.poisoned());
        rejects<std::invalid_argument>([&] { decoder.decode(p, stream, &open_gop); });
        fake.outcome = Outcome::success;
        const auto recovered = decoder.decode(picture, stream);
        fake.outcome = Outcome::no_status;
        rejects<std::runtime_error>([&] { decoder.decode(b, stream, &open_gop, &recovered); });
        CHECK(open_gop.poisoned() && recovered.poisoned() && !first.poisoned());
        CHECK(fake.last_job_mapped());
        rejects<std::logic_error>([&] { decoder.decode(picture, stream); });
        CHECK(fake.nvdec_submits == 7);
    }
    CHECK(fake.empty());
    fake.outcome = Outcome::success;

    {
        NvdecMpeg2 decoder(fake.device());
        const auto small = decoder.decode(picture, stream);
        auto cropped = picture;
        cropped.width = 854;
        cropped.height = 480;
        const auto wide = decoder.decode(cropped, stream);
        CHECK(wide.layout.width == 854 && wide.layout.stride == 896 && wide.layout.uv_offset == 524288);
        CHECK(fake.backing_size(current) == 786432 && fake.backing_size(0x410) == 8192);
        const auto setup = fake.read_binding(0x404, 0x58);
        CHECK(setup[0x54] == std::byte{0x60} && setup[0x55] == std::byte{3});
        auto p = picture;
        p.type = 2;
        const auto submitted = fake.nvdec_submits.load();
        rejects<std::invalid_argument>([&] { decoder.decode(p, stream, &small); });
        CHECK(fake.nvdec_submits == submitted);
        auto hd = picture;
        hd.width = 1920;
        hd.height = 1080;
        const auto full = decoder.decode(hd, stream);
        CHECK(full.layout.height == 1080 && full.layout.uv_offset == 2228224);
        CHECK(fake.backing_size(current) == 3538944 && fake.backing_size(0x410) == 32768);
        CHECK(fake.backing_size(0x408) == 2101248);

        auto legacy = picture;
        legacy.version = MpegVersion::mpeg1;
        legacy.f_code.fill(0);
        const auto legacy_key = decoder.decode(legacy, stream);
        CHECK(fake.method_value(0x400) == 0x2050);
        auto legacy_p = legacy;
        legacy_p.type = 2;
        legacy_p.f_code = {1, 1, 0, 0};
        rejects<std::invalid_argument>([&] { decoder.decode(legacy_p, stream, &small); });
        decoder.decode(legacy_p, stream, &legacy_key);
        rejects<std::invalid_argument>([&] { decoder.decode(p, stream, &small); });
    }
    CHECK(fake.empty());

    {
        NvdecMpeg2 decoder(fake.device());
        auto first = picture;
        first.height = 256;
        first.structure = Mpeg2Structure::top;
        first.frame_pred_frame_dct = false;
        auto second = first;
        second.structure = Mpeg2Structure::bottom;
        second.type = 2;
        const auto before = fake.nvdec_submits.load();
        rejects<std::invalid_argument>([&] { decoder.decode(first, stream); });
        rejects<std::invalid_argument>([&] { decoder.decode_fields(first, stream, first, stream); });
        auto bad_row = stream;
        bad_row.bytes[3] = std::byte{9};
        rejects<std::invalid_argument>([&] { decoder.decode_fields(first, stream, second, bad_row); });
        CHECK(fake.nvdec_submits == before);

        const auto pair = decoder.decode_fields(first, stream, second, stream);
        CHECK(fake.nvdec_submits == before + 2 && pair.layout.height == 256);
        const auto setup = fake.read_binding(0x404, 0x92);
        CHECK(setup[0x58] == std::byte{2} && setup[0x59] == std::byte{2});
        CHECK(setup[0x90] == std::byte{1});
        CHECK(fake.binding(current).mapping == fake.binding(forward).mapping);
        auto p = picture;
        p.height = 256;
        p.type = 2;
        decoder.decode(p, stream, &pair);
        CHECK(fake.nvdec_submits == before + 3);
    }
    CHECK(fake.empty());

    {
        NvdecMpeg2 decoder(fake.device());
        Vc1Picture picture;
        picture.width = 320;
        picture.height = 240;
        picture.type = 1;
        const std::vector packet{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x0d}, std::byte{0xc0}};
        const auto key = decoder.decode(picture, packet);
        CHECK(fake.method_value(0x200) == 2 && fake.method_value(0x400) == 0x2052);
        CHECK(fake.binding(0x410).permissions == DRM_TEGRA_CHANNEL_MAP_READ_WRITE);
        CHECK(fake.backing_size(0x414) == 61440 && fake.backing_size(0x418) == 16384);
        const auto bytes = fake.read_binding(0x408, 25);
        CHECK(bytes[6] == std::byte{1} && bytes[7] == std::byte{0x0d} && bytes[12] == std::byte{0x0a});
        auto field = packet;
        field[3] = std::byte{0x0c};
        rejects<std::invalid_argument>([&] { decoder.decode(picture, field); });
        picture.type = 4;
        auto bi_packet = packet;
        bi_packet[4] = std::byte{0xe0};
        const auto bi = decoder.decode(picture, bi_packet);
        picture.type = 2;
        rejects<std::invalid_argument>([&] { decoder.decode(picture, packet, &bi); });
        decoder.decode(picture, packet, &key);

        picture.profile = Vc1Profile::main;
        rejects<std::invalid_argument>([&] { decoder.decode(picture, packet, &key); });
        picture.type = 1;
        // An apparent start code in WMV3 is payload, unlike Advanced Annex B.
        const std::vector main_packet{
            std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x0d}, std::byte{0xc0},
            std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x0c}, std::byte{0xff}};
        const auto main_key = decoder.decode(picture, main_packet);
        CHECK(fake.method_value(0x200) == 2 && fake.method_value(0x400) == 0x2052);
        const auto config = fake.read_binding(0x404, 0x70);
        CHECK(config[0x64] == std::byte{1});
        picture.type = 2;
        decoder.decode(picture, main_packet, &main_key);
    }
    CHECK(fake.empty());

    {
        NvdecMpeg2 decoder(fake.device());
        Mpeg4Picture vop;
        vop.width = 320;
        vop.height = 240;
        vop.time_bits = 5;
        vop.intra.fill(16);
        vop.non_intra.fill(16);
        const std::array input{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0xb6}, std::byte{0x22}};

        const auto key = decoder.decode(vop, input.data(), input.size());
        const auto key_mapping = fake.binding(current).mapping;
        CHECK(fake.method_value(0x200) == 4 && fake.method_value(0x400) == 0x2054);
        CHECK(fake.binding(forward).mapping == key_mapping && fake.binding(backward).mapping == key_mapping);
        CHECK(fake.backing_size(0x414) == 20480 && fake.backing_size(0x418) == 12288);
        CHECK(fake.backing_size(0x4b8) == 4096);
        CHECK(fake.binding(0x418).permissions == DRM_TEGRA_CHANNEL_MAP_READ_WRITE);

        fake.write_binding_byte(0x418, 0, std::byte{0x42});
        vop.type = 1;
        const auto future = decoder.decode(vop, input.data(), input.size(), &key);
        const auto future_mapping = fake.binding(current).mapping;
        CHECK(fake.binding(forward).mapping == key_mapping && fake.binding(backward).mapping == future_mapping);
        CHECK(fake.read_binding(0x418, 1).front() == std::byte{0x42});

        vop.type = 2;
        vop.reference_distance = 2;
        decoder.decode(vop, input.data(), input.size(), &key, &future);
        CHECK(fake.binding(forward).mapping == key_mapping && fake.binding(backward).mapping == future_mapping);
        fake.outcome = Outcome::no_status;
        rejects<std::runtime_error>([&] { decoder.decode(vop, input.data(), input.size(), &key, &future); });
        CHECK(fake.last_job_mapped() && key.poisoned() && future.poisoned());
    }
    CHECK(fake.empty());
}
