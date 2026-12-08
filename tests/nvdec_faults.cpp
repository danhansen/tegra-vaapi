#include "nvdec_h264.hpp"
#include "nvdec_hevc.hpp"
#include "nvdec_vp9.hpp"
#include "rbsp.hpp"

#include "fake_nvdec.hpp"
#include "../tools/apple-mvhevc-fixture.hpp"

#include <filesystem>
#include <future>
#include <stdexcept>
#include <string_view>

namespace {

using namespace tegra::test;

template<class Error, class Run>
void reject(Run run)
{
    try {
        run();
        std::abort();
    } catch (const Error &) {}
}

void check_vp9(Outcome failure)
{
    FakeDrm fake;
    {
        auto device = fake.device();
        tegra::NvdecVp9 decoder(device);
        const auto key = vp9_packet(true);
        const auto inter = vp9_packet(false);
        const auto first = decoder.decode(key);
        CHECK(first.size() == 1 && !first.front().poisoned());

        fake.outcome = failure;
        reject<std::runtime_error>([&] { decoder.decode(inter); });
        CHECK(fake.submits == 2);
        fake.outcome = Outcome::success;
        if (failure == Outcome::macroblock_error || failure == Outcome::firmware_error_only) {
            CHECK(!first.front().poisoned());
            reject<std::invalid_argument>([&] { decoder.decode(inter); });
            CHECK(decoder.decode(key).size() == 1 && fake.submits == 3);
        } else {
            CHECK(fake.last_job_mapped());
            CHECK(first.front().poisoned());
            reject<std::logic_error>([&] { decoder.decode(key); });
            CHECK(fake.submits == 2);
            CHECK(fake.waits == (failure == Outcome::failed_submit ? 1 : 2));
        }
    }
    CHECK(fake.empty());
}

template<class Observe>
std::vector<tegra::Vp9Decoded> observe_vp9_job(FakeDrm &fake, tegra::NvdecVp9 &decoder,
                                             const std::vector<std::byte> &packet, Observe observe)
{
    fake.hold_wait(fake.submits + 1);
    auto result = std::async(std::launch::async, [&] { return decoder.decode(packet); });
    fake.await_held_wait();
    observe();
    fake.release_wait();
    return result.get();
}

void check_vp9_segment_map_recovery(Outcome failure)
{
    constexpr unsigned read_map = 0x5c8, write_map = 0x5cc;
    const auto key = vp9_packet(true, 0, 1, true, Segmentation::update);
    const auto reuse = vp9_packet(false, 0, 1, true, Segmentation::reuse);
    const auto temporal = vp9_packet(false, 0, 1, true, Segmentation::temporal_update);
    const auto parsed = tegra::parse_vp9_keyframe(key);
    CHECK(parsed.segmented && parsed.segment_map && !parsed.segment_temporal);

    FakeDrm fake;
    const auto check_segment_controls = [&](bool update, bool temporal_update) {
        const auto setup = fake.read_binding(0x404, 0x83);
        CHECK(setup[0x80] == std::byte{1} && setup[0x81] == std::byte(update) &&
              setup[0x82] == std::byte(temporal_update));
    };
    const auto device = fake.device();
    {
        auto decoder = std::make_unique<tegra::NvdecVp9>(device);
        unsigned initial_map = 0;
        const auto first = observe_vp9_job(fake, *decoder, key, [&] {
            check_segment_controls(true, false);
            initial_map = fake.binding(write_map).mapping;
            CHECK(fake.binding(read_map).mapping != initial_map);
            CHECK(fake.read_binding(read_map, 1).front() == std::byte{});
            fake.write_binding_byte(write_map, 0, std::byte{0x11});
        });
        CHECK(first.size() == 1 && !first.front().poisoned());
        const auto previous = observe_vp9_job(fake, *decoder, reuse, [&] {
            check_segment_controls(false, false);
            CHECK(fake.binding(read_map).mapping == initial_map);
            CHECK(fake.read_binding(read_map, 1).front() == std::byte{0x11});
        });
        CHECK(fake.submits == 2);

        fake.outcome = failure;
        unsigned failed_map = 0;
        reject<std::runtime_error>([&] {
            observe_vp9_job(fake, *decoder, temporal, [&] {
                check_segment_controls(true, true);
                CHECK(fake.binding(read_map).mapping == initial_map);
                CHECK(fake.read_binding(read_map, 1).front() == std::byte{0x11});
                failed_map = fake.binding(write_map).mapping;
                CHECK(failed_map != initial_map);
                fake.write_binding_byte(write_map, 0, std::byte{0x22});
            });
        });
        CHECK(fake.submits == 3);

        if (failure != Outcome::macroblock_error) {
            CHECK(fake.last_job_mapped() && previous.front().poisoned());
            CHECK(!first.front().poisoned());
            reject<std::logic_error>([&] { decoder->decode(reuse); });
            decoder = std::make_unique<tegra::NvdecVp9>(device);
        } else {
            CHECK(fake.last_job_unmapped() && !previous.front().poisoned());
            reject<std::invalid_argument>([&] { decoder->decode(reuse); });
        }
        CHECK(fake.submits == 3);

        fake.outcome = Outcome::success;
        unsigned recovered_map = 0;
        observe_vp9_job(fake, *decoder, key, [&] {
            const auto input = fake.binding(read_map).mapping;
            recovered_map = fake.binding(write_map).mapping;
            CHECK(input != initial_map && input != failed_map && input != recovered_map);
            CHECK(recovered_map != initial_map && recovered_map != failed_map);
            CHECK(fake.read_binding(read_map, 1).front() == std::byte{});
            CHECK(fake.read_binding(write_map, 1).front() == std::byte{});
            fake.write_binding_byte(write_map, 0, std::byte{0x33});
        });
        const auto recovered = observe_vp9_job(fake, *decoder, reuse, [&] {
            CHECK(fake.binding(read_map).mapping == recovered_map);
            CHECK(fake.read_binding(read_map, 1).front() == std::byte{0x33});
        });
        CHECK(recovered.size() == 1 && !recovered.front().poisoned() && fake.submits == 5);
    }
    CHECK(fake.empty());
}

tegra::H264SliceStream h264_slice(std::byte nal)
{
    const std::array header{nal, std::byte{0x80}};
    tegra::H264Slices slices(64, 2);
    slices.append(tegra::SlicePiece::complete, header.data(), header.size(), 0, header.size());
    return slices.finish();
}

void check_h264(Outcome failure)
{
    const auto key = h264_slice(std::byte{0x65});
    const auto inter = h264_slice(std::byte{0x41});
    FakeDrm fake;
    {
        tegra::NvdecH264 decoder(fake.device(), 2, 320, 240);
        const auto first = decoder.decode(key, {});
        CHECK(first.macroblocks == 300 && !first.pixels->poisoned());
        tegra::H264Picture predictive;
        predictive.id = 2;
        predictive.idr = false;
        predictive.frame_number = 1;
        predictive.refs.push_back({1, first.pixels, 0, 0, 0, false});
        fake.outcome = failure;
        reject<std::runtime_error>([&] { decoder.decode(inter, predictive); });
        const bool unresolved = failure != Outcome::macroblock_error && failure != Outcome::firmware_error_only;
        CHECK(first.pixels->poisoned() == unresolved);
        CHECK(fake.last_job_mapped() && decoder.requires_reset());
        fake.outcome = Outcome::success;
        reject<std::logic_error>([&] { decoder.decode(key, {}); });
        CHECK(fake.submits == 2 && fake.waits == (failure == Outcome::failed_submit ? 1 : 2));
    }
    CHECK(fake.empty());
}

void check_h264_fields()
{
    FakeDrm fake;
    {
        tegra::NvdecH264 decoder(fake.device(), 0, 320, 240, false);
        tegra::H264Picture top;
        top.controls.frame_mbs_only = false;
        top.field = 1;
        auto bottom = top;
        bottom.field = 2;
        bottom.idr = false;
        bottom.refs.push_back({1, nullptr, 0, 0, 0, false, 1, true});
        const auto first_stream = h264_slice(std::byte{0x65});
        const auto second_stream = h264_slice(std::byte{0x41});
        const auto before = fake.nvdec_submits.load();
        reject<std::invalid_argument>([&] { decoder.decode(first_stream, top); });
        auto wrong_parity = bottom;
        wrong_parity.field = 1;
        reject<std::invalid_argument>([&] {
            decoder.decode_fields(first_stream, top, second_stream, wrong_parity);
        });
        CHECK(fake.nvdec_submits == before);
        const auto result = decoder.decode_fields(first_stream, top, second_stream, bottom);
        CHECK(fake.nvdec_submits == before + 2 && result.macroblocks == 320);
        const auto second_config = fake.read_binding(0x404, 196);
        CHECK((std::to_integer<unsigned>(second_config[176]) & 0xe0) == 0xe0);
        CHECK((std::to_integer<unsigned>(second_config[193]) & 0x30) == 0x10);
    }
    CHECK(fake.empty());
}

void check_partial_acquisition(unsigned long request, unsigned occurrence)
{
    FakeDrm fake;
    const auto device = fake.device();
    fake.fail_acquisition(request, occurrence);
    try {
        tegra::NvdecH264 decoder(device, 2, 320, 240);
        std::abort();
    } catch (const std::system_error &error) {
        CHECK(error.code() == std::errc::not_enough_memory);
    }
    CHECK(fake.empty() && fake.submits == 0);

    {
        const std::array bytes{std::byte{0x65}, std::byte{0x80}};
        tegra::H264Slices slices(64, 2);
        slices.append(tegra::SlicePiece::complete, bytes.data(), bytes.size(), 0, bytes.size());
        tegra::NvdecH264 decoder(device, 2, 320, 240);
        const auto frame = decoder.decode(slices.finish(), {});
        CHECK(frame.macroblocks == 300 && !frame.pixels->poisoned());
        CHECK(fake.nvdec_submits == 1);
    }
    CHECK(fake.empty());
}

void check_h264_mvc()
{
    const auto slice = [](std::initializer_list<unsigned> header) {
        std::vector<std::byte> bytes;
        for (const auto value : header)
            bytes.push_back(static_cast<std::byte>(value));
        tegra::H264Slices slices(64, 2);
        slices.append(tegra::SlicePiece::complete, bytes.data(), bytes.size(), 0, bytes.size());
        return slices.finish();
    };
    FakeDrm fake;
    {
        tegra::NvdecH264 decoder(fake.device(), 4, 320, 240, true, true);
        tegra::H264Picture base;
        base.mvc.emplace();
        auto dependent = base;
        dependent.mvc->view_id = 1;
        dependent.id = 2;
        dependent.idr = false;
        const auto idr_slice = slice({0x65, 0x80});
        const auto mvc_slice = slice({0x54, 0x40, 0, 0x41, 0x80});
        reject<std::invalid_argument>([&] { decoder.decode(mvc_slice, dependent); });
        const auto first = decoder.decode(idr_slice, base);
        dependent.refs = {{1, first.pixels, 0, 0, 0, false}, {1, first.pixels, 0, 0, 0, false}};
        dependent.mvc->inter_view = {{{0}, {1}}};
        const auto second = decoder.decode(mvc_slice, dependent);
        CHECK(fake.nvdec_submits == 2);
        const auto config = fake.read_binding(0x404, 705);
        CHECK(config[672] == std::byte{1} && config[673] == std::byte{1});
        CHECK(config[688] == std::byte{0} && config[704] == std::byte{1});
        CHECK(config[192] == config[208]);

        auto next_base = base;
        next_base.id = 3;
        next_base.idr = false;
        next_base.frame_number = 1;
        next_base.refs = {{1, first.pixels, 0, 0, 0, false}};
        const auto third = decoder.decode(slice({0x41, 0x80}), next_base);
        dependent.id = 4;
        dependent.frame_number = 1;
        dependent.refs = {{2, second.pixels, 0, 0, 0, false},
                          {3, third.pixels, 1, 0, 0, false},
                          {3, third.pixels, 1, 0, 0, false}};
        dependent.mvc->inter_view = {{{1}, {2}}};
        decoder.decode(mvc_slice, dependent);
        CHECK(fake.nvdec_submits == 4);
    }
    CHECK(fake.empty());
}

void check_hevc(Outcome failure)
{
    const std::vector<std::byte> idr{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
        std::byte{0x26}, std::byte{1}, std::byte{0xac}, std::byte{0x80}};
    BitWriter inter;
    inter.bytes = {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{2}, std::byte{1}};
    inter.push(0b11010, 5); // First slice, PPS zero and P slice.
    inter.push(1, 8); // POC 1.
    inter.push(0, 1); // Explicit short-term RPS.
    inter.push(0b010111, 6); // One used negative ref at POC - 1, no positive ref.
    inter.bytes.push_back(std::byte{0x80});

    FakeDrm fake;
    {
        tegra::HevcSequence sequence;
        sequence.width = 320;
        sequence.height = 240;
        tegra::NvdecHevc decoder(fake.device(), 8, sequence.width, sequence.height);
        const auto first = decoder.decode_idr(sequence, idr);
        CHECK(first.intra_blocks == 1200 && !first.pixels->poisoned() && !decoder.requires_reset());
        fake.outcome = failure;
        const tegra::HevcPicture predictive{2, 1, false, false, true, {1}};
        reject<std::runtime_error>([&] { decoder.decode(sequence, predictive, inter.bytes); });
        const bool unresolved = failure != Outcome::macroblock_error &&
                                failure != Outcome::firmware_error_only;
        CHECK(first.pixels->poisoned() == unresolved);
        CHECK(decoder.requires_reset());
        if (unresolved) {
            CHECK(fake.last_job_mapped());
        } else {
            // Slot zero is the retained picture and slot one is the failed output.
            CHECK(fake.binding(0x430).mapping != fake.binding(0x434).mapping);
            CHECK(!fake.binding_mapped(0x430) && !fake.binding_mapped(0x434));
            CHECK(fake.binding_mapped(0x424)); // Session-owned status workspace.
        }
        fake.outcome = Outcome::success;
        reject<std::logic_error>([&] { decoder.decode(sequence, predictive, inter.bytes); });
        reject<std::logic_error>([&] { decoder.decode_idr(sequence, idr); });
        CHECK(fake.submits == 2 && fake.waits == (failure == Outcome::failed_submit ? 1 : 2));
    }
    CHECK(fake.empty());

    {
        tegra::HevcSequence sequence;
        sequence.width = 320;
        sequence.height = 240;
        tegra::NvdecHevc decoder(fake.device(), 8, sequence.width, sequence.height);
        const auto first = decoder.decode_idr(sequence, idr);
        const tegra::HevcPicture predictive{2, 1, false, false, true, {1}};
        const auto second = decoder.decode(sequence, predictive, inter.bytes);
        CHECK(first.pixels != second.pixels && !first.pixels->poisoned() && !second.pixels->poisoned());
        CHECK(!decoder.requires_reset() && fake.submits == 4);
    }
    CHECK(fake.empty());
}

std::array<std::vector<std::byte>, 2> multiview_pair()
{
    std::array<std::vector<std::byte>, 2> payloads;
    payloads[0] = {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                   std::byte{0x28}, std::byte{1}, std::byte{0xac}, std::byte{0x80}};
    tegra::Rbsp layer;
    layer.bit(true);
    layer.bit(false);
    layer.ue(1); // PPS 1.
    layer.ue(1); // P slice.
    layer.bits(0, 11);
    layer.bit(false); // Inline temporal RPS with no entries.
    layer.ue(0);
    layer.ue(0);
    layer.bit(false); // Temporal MVP.
    layer.bits(0, 2); // SAO.
    layer.bit(false); // Keep one default active L0 entry.
    layer.finish(payloads[1], {42, 9});
    payloads[1].push_back(std::byte{0x80});
    return payloads;
}

void check_hevc_multiview_start(Outcome failure)
{
    const auto payloads = multiview_pair();
    const tegra::HevcLayerSyntax enhancement{1, 1, true, false, false};
    std::array<tegra::HevcSequence, 2> sequences;
    for (auto &sequence : sequences) {
        sequence.width = 320;
        sequence.height = 240;
        sequence.poc_bits = 11;
    }
    const auto word = [](const std::vector<std::byte> &setup, unsigned offset) {
        unsigned result = 0;
        for (unsigned i = 0; i < 4; ++i)
            result |= std::to_integer<unsigned>(setup.at(offset + i)) << (8 * i);
        return result;
    };

    FakeDrm fake;
    {
        tegra::NvdecHevc decoder(fake.device(), 8, 320, 240);
        reject<std::logic_error>([&] { decoder.decode_multiview_dependent(); });
        auto bad = payloads;
        bad[1][5] = std::byte{1};
        reject<std::invalid_argument>([&] { decoder.decode_multiview_base(sequences, bad, enhancement, true); });
        CHECK(fake.submits == 0 && !decoder.requires_reset());

        auto second_slice = payloads;
        tegra::Rbsp continuation;
        continuation.bit(false); // Not the first segment.
        continuation.bit(false); // No output of prior pictures.
        continuation.ue(1); // PPS 1.
        continuation.bits(1, 5); // Address one in the 5x4 CTB grid.
        continuation.ue(1); // P slice.
        continuation.bits(0, 11);
        continuation.bit(false);
        continuation.ue(0);
        continuation.ue(0);
        continuation.bit(false); // Temporal MVP.
        continuation.bits(0, 2);
        continuation.bit(true); // Override L0 to two entries.
        continuation.ue(1);
        continuation.finish(second_slice[1], {42, 9});
        second_slice[1].push_back(std::byte{0x80});
        const tegra::HevcListSyntax lists{{1, 1}, true, true};
        const auto parsed = tegra::parse_hevc_access_unit(second_slice[1], 20, {}, 0, 11, {}, false,
                                                        &lists, &enhancement);
        CHECK(parsed.size() == 2 && parsed[0].active[0] == 1 && parsed[1].active[0] == 2);
        reject<std::invalid_argument>([&] {
            decoder.decode_multiview_base(sequences, second_slice, enhancement, true);
        });
        CHECK(fake.submits == 0 && !decoder.requires_reset());

        fake.hold_wait(1);
        auto decoded = std::async(std::launch::async, [&] {
            auto base_picture = decoder.decode_multiview_base(sequences, payloads, enhancement, true);
            return std::array{std::move(base_picture), decoder.decode_multiview_dependent()};
        });
        fake.await_held_wait();
        const auto base_setup = fake.read_binding(0x404, 0x100);
        CHECK(word(base_setup, 0xfc) == 0x4081 && word(base_setup, 0xb4) == 0x02000101);
        const auto base_y = fake.binding(0x430);
        const auto base_uv = fake.binding(0x474);
        fake.write_binding_byte(0x430, 0, std::byte{0x36});
        fake.fail_next_nvdec(failure);
        fake.release_wait(2);

        fake.await_held_wait();
        const auto candidate = fake.read_binding(0x404, 0x100);
        CHECK(word(candidate, 0xfc) == 0xc183 && word(candidate, 0xb4) == 0x02010100);
        CHECK(word(candidate, 0xb8) == 14 && word(candidate, 0x70) == 0x80000000);
        const auto ref_y = fake.binding(0x430);
        const auto ref_uv = fake.binding(0x474);
        const auto dst_y = fake.binding(0x434);
        const auto dst_uv = fake.binding(0x478);
        CHECK(ref_y.backing_offset == base_y.backing_offset && ref_uv.backing_offset == base_uv.backing_offset);
        CHECK(ref_y.offset == 0 && ref_uv.offset == base_uv.offset && dst_uv.offset == base_uv.offset);
        CHECK(ref_y.permissions == DRM_TEGRA_CHANNEL_MAP_READ && ref_y.mapping == ref_uv.mapping);
        CHECK(dst_y.permissions == (DRM_TEGRA_CHANNEL_MAP_READ | DRM_TEGRA_CHANNEL_MAP_WRITE) &&
              dst_y.mapping == dst_uv.mapping && dst_y.backing_offset != ref_y.backing_offset);
        CHECK(fake.read_binding(0x430, 1).front() == std::byte{0x36});
        fake.write_binding_byte(0x434, 0, std::byte{0x72});
        fake.release_wait();
        if (failure == Outcome::success) {
            const auto pictures = decoded.get();
            CHECK(pictures[0].pixels != pictures[1].pixels && !decoder.requires_reset());
            CHECK(pictures[0].pixels->map_cpu().data()[0] == std::byte{0x36});
            CHECK(pictures[1].pixels->map_cpu().data()[0] == std::byte{0x72});
            reject<std::logic_error>([&] { decoder.decode_idr(sequences[0], payloads[0]); });
        } else {
            reject<std::runtime_error>([&] { decoded.get(); });
            CHECK(decoder.requires_reset());
            if (failure == Outcome::timeout)
                CHECK(fake.last_job_mapped());
            else
                CHECK(!fake.binding_mapped(0x430) && !fake.binding_mapped(0x434));
        }
        reject<std::logic_error>([&] { decoder.decode_multiview_base(sequences, payloads, enhancement, true); });
        CHECK(fake.nvdec_submits == 2 && fake.waits == 2);
    }
    CHECK(fake.empty());
}

void check_hevc_base_only()
{
    const auto packets = multiview_pair();
    const tegra::HevcLayerSyntax layer{1, 1, true, false, false};
    std::array<tegra::HevcSequence, 2> sequences;
    for (auto &sequence : sequences) {
        sequence.width = 320;
        sequence.height = 240;
        sequence.poc_bits = 11;
    }
    FakeDrm fake;
    {
        tegra::NvdecHevc decoder(fake.device(), 8, 320, 240);
        const auto base = decoder.decode_multiview_base(sequences, packets, layer, true);
        CHECK(!base.pixels->poisoned() && !decoder.requires_reset() && fake.nvdec_submits == 1);
        // A verifier can discard the pair without advancing the decoder.
    }
    CHECK(fake.nvdec_submits == 1 && fake.empty());
}

void check_apple_fixture(const std::filesystem::path &path, bool temporal)
{
    using tegra::diagnostic::read_binary;
    const auto fixture = tegra::diagnostic::read_apple_pair(path);
    const auto &packets = fixture.packets;
    auto guarded_setup = read_binary(path / "base-setup.bin");
    const auto scaling = read_binary(path / "scaling.bin");
    const auto tiles = read_binary(path / "tiles.bin");
    CHECK(guarded_setup.size() == 4096 && tiles.size() == 4096);
    CHECK(guarded_setup[0xfc] == std::byte{0} && guarded_setup[0xfd] == std::byte{0});

    FakeDrm fake;
    {
        const auto &base = fixture.sequences[0];
        tegra::NvdecHevc decoder(fake.device(), base.depth, base.width, base.height);
        fake.hold_wait(1);
        auto decoded = std::async(std::launch::async, [&] {
            auto first = decoder.decode_multiview_base(fixture.sequences, packets, fixture.layer, true);
            return std::array{std::move(first), decoder.decode_multiview_dependent()};
        });
        fake.await_held_wait();
        auto base_setup = fake.read_binding(0x404, 4096);
        CHECK(base_setup[0xfc] == std::byte{0x81} && base_setup[0xfd] == std::byte{0x40});
        base_setup[0xfc] = base_setup[0xfd] = std::byte{0};
        CHECK(base_setup == guarded_setup);
        CHECK(fake.read_binding(0x408, packets[0].size()) == packets[0]);
        CHECK(fake.read_binding(0x580, scaling.size()) == scaling);
        CHECK(fake.read_binding(0x584, tiles.size()) == tiles);
        const auto base_y = fake.binding(0x430);
        const auto base_uv = fake.binding(0x474);
        fake.release_wait(2);

        fake.await_held_wait();
        const auto setup = fake.read_binding(0x404, 4096);
        CHECK(setup[0xfc] == std::byte{0x83} && setup[0xfd] == std::byte{0xc1});
        CHECK(fake.read_binding(0x408, packets[1].size()) == packets[1]);
        CHECK(fake.read_binding(0x580, scaling.size()) == scaling);
        CHECK(fake.read_binding(0x584, tiles.size()) == tiles);
        const auto ref_y = fake.binding(0x430);
        const auto ref_uv = fake.binding(0x474);
        const auto dst_y = fake.binding(0x434);
        const auto dst_uv = fake.binding(0x478);
        CHECK(ref_y.backing_offset == base_y.backing_offset && ref_uv.backing_offset == base_uv.backing_offset);
        CHECK(ref_y.mapping == ref_uv.mapping && ref_y.permissions == DRM_TEGRA_CHANNEL_MAP_READ);
        CHECK(dst_y.mapping == dst_uv.mapping && dst_y.backing_offset != ref_y.backing_offset);
        CHECK(dst_y.permissions == (DRM_TEGRA_CHANNEL_MAP_READ | DRM_TEGRA_CHANNEL_MAP_WRITE));
        constexpr unsigned luma = 1280 * 2560, chroma = luma / 2;
        CHECK(ref_y.offset == 0 && dst_y.offset == 0 && ref_uv.offset == luma && dst_uv.offset == luma);
        CHECK(ref_uv.offset + chroma <= fake.backing_size(0x474));
        CHECK(dst_uv.offset + chroma <= fake.backing_size(0x478));
        fake.release_wait();
        const auto results = decoded.get();
        CHECK(results[0].pixels != results[1].pixels && fake.nvdec_submits == 2 && fake.waits == 2);
        if (temporal) {
            const std::array packets4{read_binary(path / "base-poc4.hevc"),
                                      read_binary(path / "dependent-poc4.hevc")};
            const std::array<tegra::HevcPicture, 2> pictures{{
                {3, 4, false, false, true, {1}}, {4, 4, false, false, true, {2}}
            }};
            auto wrong = pictures;
            wrong[1].references = {1}; // The base has the same POC as the required enhancement reference.
            reject<std::invalid_argument>([&] {
                decoder.decode_multiview_base(fixture.sequences, packets4, fixture.layer, true, wrong);
            });
            CHECK(fake.nvdec_submits == 2);

            fake.hold_wait(3);
            auto pair4 = std::async(std::launch::async, [&] {
                auto first = decoder.decode_multiview_base(fixture.sequences, packets4, fixture.layer, true, pictures);
                return std::array{std::move(first), decoder.decode_multiview_dependent()};
            });
            fake.await_held_wait();
            CHECK(fake.binding(0x430).backing_offset == base_y.backing_offset);
            CHECK(fake.binding(0x434).backing_offset == base_y.backing_offset);
            const auto base4 = fake.binding(0x438);
            CHECK(base4.backing_offset != dst_y.backing_offset);
            fake.release_wait(4);
            fake.await_held_wait();
            CHECK(fake.binding(0x434).backing_offset == dst_y.backing_offset);
            CHECK(fake.binding(0x438).backing_offset == base4.backing_offset);
            CHECK(fake.binding(0x43c).backing_offset != dst_y.backing_offset);
            CHECK(fake.binding(0x43c).backing_offset != base4.backing_offset);
            const auto setup4 = fake.read_binding(0x404, 0x100);
            CHECK(setup4[0x70] == std::byte{2} && setup4[0x73] == std::byte{0x20});
            CHECK(setup4[0x74] == std::byte{1} && setup4[0x75] == std::byte{2});
            CHECK(setup4[0x84] == std::byte{1} && setup4[0x85] == std::byte{2});
            CHECK(setup4[0x96] == std::byte{4} && setup4[0x98] == std::byte{0});
            fake.release_wait();
            CHECK(pair4.get()[1].pixels && fake.nvdec_submits == 4 && fake.waits == 4);
            std::puts("POC 4: layer-specific temporal references, inter-layer mask and bounded temporary lists match");
        }
    }
    CHECK(fake.empty());
    std::puts("Apple pair: guarded base setup matches except v2; both streams and IQ match; distinct bounded planes");
}

}  // namespace

int main(int argc, char **argv)
{
    const std::string_view mode = argc == 3 ? argv[1] : "";
    if (mode == "--apple-mvhevc" || mode == "--apple-mvhevc-temporal") {
        check_apple_fixture(argv[2], mode == "--apple-mvhevc-temporal");
        return 0;
    }
    if (argc != 1)
        return 2;
    check_vp9(Outcome::failed_submit);
    check_vp9(Outcome::timeout);
    check_vp9(Outcome::no_status);
    check_vp9(Outcome::macroblock_error);
    check_vp9(Outcome::firmware_error_only);
    check_vp9(Outcome::statistics_only);
    check_vp9_segment_map_recovery(Outcome::macroblock_error);
    check_vp9_segment_map_recovery(Outcome::timeout);
    check_vp9_segment_map_recovery(Outcome::statistics_only);
    check_h264(Outcome::failed_submit);
    check_h264(Outcome::timeout);
    check_h264(Outcome::no_status);
    check_h264(Outcome::macroblock_error);
    check_h264(Outcome::firmware_error_only);
    check_h264(Outcome::statistics_only);
    check_h264_fields();
    check_partial_acquisition(DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE, 1);
    check_partial_acquisition(DRM_IOCTL_TEGRA_CHANNEL_MAP, 3);
    check_h264_mvc();
    check_hevc(Outcome::macroblock_error);
    check_hevc(Outcome::firmware_error_only);
    check_hevc(Outcome::failed_submit);
    check_hevc(Outcome::timeout);
    check_hevc(Outcome::no_status);
    check_hevc(Outcome::statistics_only);
    check_hevc_base_only();
    check_hevc_multiview_start(Outcome::success);
    check_hevc_multiview_start(Outcome::timeout);
    check_hevc_multiview_start(Outcome::firmware_error_only);
}
