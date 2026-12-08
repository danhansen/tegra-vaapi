#include "fake_nvdec.hpp"
#include "nvenc_h264.hpp"
#include "nvenc_hevc.hpp"
#include "nvenc_vp9.hpp"

#include <stdexcept>
#include <string_view>
#include <system_error>

namespace {

using namespace tegra;
using namespace tegra::test;

template<class Run>
void expect_picture_failure(Outcome outcome, const char *timeout, const char *invalid, Run run)
{
    try {
        run();
        std::abort();
    } catch (const std::system_error &error) {
        CHECK(outcome == Outcome::failed_submit && error.code() == std::errc::bad_address);
    } catch (const std::runtime_error &error) {
        const std::string_view message(error.what());
        CHECK((outcome == Outcome::timeout && message == timeout) ||
              (outcome == Outcome::no_status && message.substr(0, std::char_traits<char>::length(invalid)) == invalid));
    }
}

template<class Run>
void expect_retired_session(Run run)
{
    try {
        run();
        std::abort();
    } catch (const std::logic_error &) {}
}

void check_h264(Outcome failure)
{
    FakeDrm fake;
    const auto device = fake.device();
    const auto layout = NvencH264::input_layout();
    const NvencH264PreparedInput prepared{layout};
    const auto allocate_input = [&] { return NvencH264::allocate_prepared_input(device, layout); };
    const auto allocate_reconstruction = [&] {
        return std::make_shared<GemBuffer>(device, NvencH264::reconstruction_size(layout));
    };
    NvencIdrParameters params;
    params.headers.max_references = params.headers.default_l0_references = 1;
    const bool unresolved = failure != Outcome::no_status;
    {
        Vic42 vic(device);
        NvencH264 encoder(device);
        const auto reference = allocate_reconstruction();
        const auto first = encoder.encode_idr(vic, allocate_input(), prepared, params, reference);
        CHECK(!first.packet.empty() && !reference->poisoned() && fake.submits == 1);

        auto source = allocate_input();
        auto reconstruction = allocate_reconstruction();
        const std::weak_ptr<GemBuffer> held_source = source, held_reconstruction = reconstruction;
        fake.fail_next_nvenc(failure);
        expect_picture_failure(failure, "H.264 NVENC picture timed out", "invalid NVENC packet status", [&] {
            encoder.encode_p(vic, source, prepared, params, reconstruction);
        });
        CHECK(fake.submits == 2 && fake.waits == (failure == Outcome::failed_submit ? 1U : 2U));
        CHECK(fake.vic_submits == 0);
        for (const auto &buffer : {source, reconstruction, reference})
            CHECK(buffer->poisoned() == unresolved);
        source.reset();
        reconstruction.reset();
        CHECK(!held_source.expired());
        CHECK(held_reconstruction.expired() != unresolved);
        CHECK(fake.last_job_mapped() == unresolved);

        expect_retired_session([&] {
            encoder.encode_idr(vic, allocate_input(), prepared, params, allocate_reconstruction());
        });
        CHECK(fake.submits == 2);

        NvencH264 replacement(device);
        const auto recovered = replacement.encode_idr(vic, allocate_input(), prepared, params, allocate_reconstruction());
        CHECK(recovered.packet == first.packet && fake.submits == 3);
    }
    CHECK(fake.empty());
}

void check_hevc(Outcome failure)
{
    FakeDrm fake;
    const auto device = fake.device();
    constexpr auto format = Pixel420::nv12;
    const bool unresolved = failure != Outcome::no_status;
    {
        Vic42 vic(device);
        NvencHevc encoder(device, 320, 240, format);
        auto source = std::make_shared<GemBuffer>(device, encoder.source_layout().size());
        const auto first = encoder.encode_idr(vic, source, 25);
        CHECK(!first.packet.empty() && !first.reconstruction->poisoned());
        CHECK(fake.submits == 2 && fake.vic_submits == 1);

        fake.fail_next_nvenc(failure);
        expect_picture_failure(failure, "HEVC NVENC picture timed out", "invalid HEVC picture status", [&] {
            encoder.encode_p(vic, source, 25);
        });
        CHECK(fake.submits == 4 && fake.vic_submits == 2);
        CHECK(fake.waits == (failure == Outcome::failed_submit ? 3U : 4U));
        CHECK(first.reconstruction->poisoned() == unresolved);
        // The VIC upload has completed. NVENC reads its private backing.
        CHECK(!source->poisoned());
        CHECK(fake.last_job_mapped());

        expect_retired_session([&] { encoder.snapshot_reconstruction(); });
        expect_retired_session([&] { encoder.encode_idr(vic, source, 25); });
        CHECK(fake.submits == 4);

        NvencHevc replacement(device, 320, 240, format);
        const auto recovered = replacement.encode_idr(vic, source, 25);
        CHECK(recovered.packet == first.packet && fake.submits == 6);
        CHECK(!recovered.reconstruction->poisoned());
    }
    CHECK(fake.empty());
}

void check_hevc_lookahead(Outcome current_failure, bool fail_tile, bool no_spare = false)
{
    FakeDrm fake;
    const auto device = fake.device();
    {
        Vic42 vic(device);
        NvencHevc encoder(device, 320, 240, Pixel420::nv12);
        const auto source = std::make_shared<GemBuffer>(device, encoder.source_layout().size());
        const auto next = std::make_shared<GemBuffer>(device, encoder.source_layout().size());
        encoder.encode_idr(vic, source, 25);
        NvencInputPreparation preparation;
        NvencInputPipeline pipeline{false, [&] {
            if (no_spare)
                fake.fail_acquisition(DRM_IOCTL_TEGRA_CHANNEL_MAP, 1);
            if (fail_tile)
                fake.fail_next_vic(Outcome::failed_submit);
            return NvencNextInput{next, &preparation};
        }};
        fake.fail_next_nvenc(current_failure);
        const auto encode = [&] {
            return encoder.encode_p(vic, source, 25, {}, false, {}, {}, nullptr, &pipeline);
        };
        if (current_failure == Outcome::success) {
            CHECK(!encode().packet.empty());
        } else {
            expect_picture_failure(current_failure, "HEVC NVENC picture timed out", "invalid HEVC picture status", encode);
            expect_retired_session([&] { encoder.encode_idr(vic, source, 25); });
        }
        CHECK(preparation.ready == (!fail_tile && !no_spare));
        CHECK(bool(preparation.failure) == fail_tile);
        CHECK(next->poisoned() == fail_tile);
        if (!fail_tile && current_failure == Outcome::success) {
            const auto uploads = fake.vic_submits.load();
            NvencInputPipeline consume{preparation.ready, [] { return NvencNextInput{}; }};
            CHECK(!encoder.encode_p(vic, next, 25, {}, false, {}, {}, nullptr, &consume).packet.empty());
            CHECK(fake.vic_submits == uploads + unsigned(no_spare));
        }
    }
    CHECK(fake.empty());
}

// Run through two slot exchanges and then change the source identity. The
// last picture must retile even though its queued job carries a ready bit.
template<class Encode>
void check_slot_exchange(FakeDrm &fake, const std::shared_ptr<DrmDevice> &device, Nv12Layout layout, Encode encode)
{
    auto a = std::make_shared<GemBuffer>(device, layout.size());
    auto b = std::make_shared<GemBuffer>(device, layout.size());
    NvencInputPreparation first, second, third;
    NvencInputPipeline stage{false, [&] { return NvencNextInput{b, &first, layout}; }};
    encode(a, &stage);
    CHECK(first.ready && !first.failure);
    const auto uploads = fake.vic_submits.load();
    NvencInputPipeline swap{true, [&] { return NvencNextInput{a, &second, layout}; }};
    encode(b, &swap);
    CHECK(second.ready && !second.failure && fake.vic_submits == uploads + 1);
    NvencInputPipeline reuse{true, [&] { return NvencNextInput{b, &third, layout}; }};
    encode(a, &reuse);
    CHECK(third.ready && !third.failure && fake.vic_submits == uploads + 2);
    NvencInputPipeline changed{true, [] { return NvencNextInput{}; }};
    encode(a, &changed);
    CHECK(fake.vic_submits == uploads + 3);
}

void check_staging()
{
    FakeDrm fake;
    const auto device = fake.device();
    constexpr Nv12Layout linear{320, 240, 512};
    {
        Vic42 vic(device);
        auto source = std::make_shared<GemBuffer>(device, linear.size());
        NvencH264 avc(device);
        NvencIdrParameters params;
        params.headers.max_references = params.headers.default_l0_references = 1;
        auto reconstruction = [&] {
            return std::make_shared<GemBuffer>(device, NvencH264::reconstruction_size(NvencH264::input_layout()));
        };
        avc.encode_idr(vic, source, linear, params, reconstruction());
        check_slot_exchange(fake, device, linear, [&](auto pixels, auto pipeline) {
            avc.encode_p(vic, pixels, linear, params, reconstruction(), pipeline);
        });

        NvencVp9 vp9(device);
        vp9.encode_keyframe(vic, source, linear);
        check_slot_exchange(fake, device, linear, [&](auto pixels, auto pipeline) {
            vp9.encode_inter(vic, pixels, linear, 11, 80, 0, pipeline);
        });
    }
    CHECK(fake.empty());
}

void check_vp9(Outcome failure)
{
    FakeDrm fake;
    const auto device = fake.device();
    constexpr Nv12Layout layout{320, 240, 512};
    const bool unresolved = failure != Outcome::no_status;
    {
        Vic42 vic(device);
        NvencVp9 encoder(device);
        auto source = std::make_shared<GemBuffer>(device, layout.size());
        const auto first = encoder.encode_keyframe(vic, source, layout);
        CHECK(!first.packet.empty() && !first.luma->poisoned() && !first.chroma->poisoned());
        CHECK(fake.submits == 2 && fake.vic_submits == 1);

        fake.fail_next_nvenc(failure);
        expect_picture_failure(failure, "VP9 NVENC picture timed out", "invalid VP9 completion record", [&] {
            encoder.encode_inter(vic, source, layout);
        });
        CHECK(fake.submits == 4 && fake.vic_submits == 2);
        CHECK(fake.waits == (failure == Outcome::failed_submit ? 3U : 4U));
        CHECK(first.luma->poisoned() == unresolved && first.chroma->poisoned() == unresolved);
        CHECK(!source->poisoned() && fake.last_job_mapped());

        try {
            encoder.encode_inter(vic, source, layout);
            std::abort();
        } catch (const std::invalid_argument &error) {
            CHECK(std::string_view(error.what()) == "VP9 inter frame requires a current reference chain");
        }
        CHECK(fake.submits == 4);

        // A keyframe starts a new workspace and reference chain.
        const auto recovered = encoder.encode_keyframe(vic, source, layout);
        CHECK(recovered.packet == first.packet && fake.submits == 6);
        CHECK(recovered.luma != first.luma && recovered.chroma != first.chroma);
        CHECK(!recovered.luma->poisoned() && !recovered.chroma->poisoned());
        const auto predicted = encoder.encode_inter(vic, source, layout);
        CHECK(!predicted.packet.empty() && predicted.packet != recovered.packet && fake.submits == 8);
    }
    CHECK(fake.empty());
}

}  // namespace

int main()
{
    check_staging();
    check_hevc_lookahead(Outcome::success, false);
    check_hevc_lookahead(Outcome::success, true);
    check_hevc_lookahead(Outcome::success, false, true);
    check_hevc_lookahead(Outcome::timeout, false);
    check_hevc_lookahead(Outcome::no_status, false);
    for (const auto failure : {Outcome::failed_submit, Outcome::timeout, Outcome::no_status}) {
        check_h264(failure);
        check_hevc(failure);
        check_vp9(failure);
    }
}
