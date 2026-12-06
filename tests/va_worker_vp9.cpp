#include "fake_nvdec.hpp"
#include "va_state.hpp"
#include "vp9_header.hpp"

#include <future>

namespace {
using namespace tegra;
using namespace tegra::test;
using namespace tegra::va;

constexpr unsigned width = 320, height = 240;
constexpr std::uint64_t wait_ns = 5'000'000'000;

struct Target {
    VASurfaceID id;
    std::shared_ptr<Surface> surface;
};

Target target(Display &display)
{
    auto surface = std::make_shared<Surface>();
    surface->layout = {width, height, 512};
    return {display.surfaces.insert(surface), std::move(surface)};
}

Picture picture(const std::shared_ptr<DecodeSession> &session, const Target &destination,
                bool key, VASurfaceID reference = VA_INVALID_SURFACE, unsigned slot = 0,
                unsigned refresh = 1, bool visible = true)
{
    Picture out;
    out.profile = VAProfileVP9Profile0;
    out.decode = session;
    out.destination = destination.surface;
    out.destination_id = destination.id;
    out.vp9.emplace();
    const auto previous = parse_vp9_keyframe(vp9_packet(true));
    Vp9ReferenceMap slots{};
    slots.fill(vp9_reference_geometry(previous));
    auto bytes = vp9_packet(key, slot, refresh, visible);
    const auto frame = parse_vp9_frame(bytes, slots, &previous);

    auto &input = *out.vp9;
    auto &p = input.parameters.emplace();
    p.profile = 0;
    p.bit_depth = 8;
    p.frame_width = width;
    p.frame_height = height;
    p.frame_header_length_in_bytes = frame.header_bytes;
    p.first_partition_size = frame.compressed_bytes;
    p.reference_frames[slot] = reference;
    auto &flags = p.pic_fields.bits;
    flags.subsampling_x = flags.subsampling_y = 1;
    flags.frame_type = !key;
    flags.show_frame = visible;
    flags.refresh_frame_context = 1;
    flags.frame_parallel_decoding_mode = 1;
    flags.last_ref_frame = flags.golden_ref_frame = flags.alt_ref_frame = slot;
    if (!key)
        flags.mcomp_filter_type = 4;
    auto &slice = input.slice.emplace();
    slice.slice_data_size = bytes.size();
    CHECK(input.append(VASliceDataBufferType, bytes.size(), bytes) == VA_STATUS_SUCCESS);
    return out;
}

VAStatus enqueue(Display &display, Picture &pic)
{
    return display.enqueue_vp9(pic, pic.vp9->finish(pic.profile, width, height));
}

void queue(Display &display, Picture pic)
{
    std::lock_guard lock(display.mutex);
    CHECK(display.retain_decode_references(pic) == VA_STATUS_SUCCESS);
    CHECK(enqueue(display, pic) == VA_STATUS_SUCCESS);
}

VAStatus wait(Display &display, const Target &value, std::uint64_t timeout = wait_ns)
{
    std::unique_lock lock(display.mutex);
    return display.wait(*value.surface, lock, timeout);
}

void check_generations()
{
    FakeDrm fake;
    {
        Display display(fake.device());
        auto session = std::make_shared<DecodeSession>(width, height);
        auto first = target(display);
        const auto next = target(display), hidden = target(display);
        const auto shown_later = target(display), wrong = target(display);
        fake.hold_wait(1);
        queue(display, picture(session, first, true));
        fake.await_held_wait();
        queue(display, picture(session, next, false, first.id));
        CHECK(wait(display, first, 0) == VA_STATUS_ERROR_TIMEDOUT);
        CHECK(wait(display, next, 0) == VA_STATUS_ERROR_TIMEDOUT);
        const std::weak_ptr<Surface> retired = first.surface;
        {
            std::lock_guard lock(display.mutex);
            CHECK(display.surfaces.remove(first.id) == first.surface);
            CHECK(!display.surfaces.lookup(first.id) && target(display).id != first.id);
            first.surface.reset();
            CHECK(!retired.expired());
        }
        fake.release_wait();
        CHECK(wait(display, next) == VA_STATUS_SUCCESS);
        CHECK(retired.expired() && fake.nvdec_submits == 2);

        queue(display, picture(session, hidden, false, next.id, 0, 1U << 5, false));
        CHECK(wait(display, hidden) == VA_STATUS_SUCCESS);
        CHECK(hidden.surface->tiled && hidden.surface->tiled->vp9);
        queue(display, picture(session, shown_later, false, hidden.id, 5));
        CHECK(wait(display, shown_later) == VA_STATUS_SUCCESS);

        // A live surface from this context still cannot stand in for a
        // different generation retained in the codec's logical slot.
        queue(display, picture(session, wrong, false, next.id, 5));
        CHECK(wait(display, wrong) == VA_STATUS_ERROR_DECODING_ERROR);
        CHECK(fake.nvdec_submits == 4);
        auto stale = picture(session, wrong, false, hidden.id, 5);
        {
            std::lock_guard lock(display.mutex);
            CHECK(display.retain_decode_references(stale) == VA_STATUS_SUCCESS);
            auto replacement = picture(session, hidden, true);
            CHECK(enqueue(display, replacement) == VA_STATUS_SUCCESS);
            CHECK(enqueue(display, stale) == VA_STATUS_ERROR_INVALID_SURFACE);
        }
        CHECK(wait(display, hidden) == VA_STATUS_SUCCESS && fake.nvdec_submits == 5);
    }
    CHECK(fake.empty());
}

void check_failed_dependency()
{
    FakeDrm fake;
    {
        Display display(fake.device());
        auto session = std::make_shared<DecodeSession>(width, height);
        const auto key = target(display), broken = target(display), depends = target(display);
        const auto other_slot = target(display);
        queue(display, picture(session, key, true));
        CHECK(wait(display, key) == VA_STATUS_SUCCESS);
        fake.outcome = Outcome::macroblock_error;
        fake.hold_wait(2);
        queue(display, picture(session, broken, false, key.id));
        fake.await_held_wait();

        queue(display, picture(session, depends, false, broken.id));
        queue(display, picture(session, other_slot, false, key.id, 1));
        fake.outcome = Outcome::success;
        fake.release_wait();
        CHECK(wait(display, depends) == VA_STATUS_ERROR_DECODING_ERROR);
        CHECK(wait(display, other_slot) == VA_STATUS_ERROR_DECODING_ERROR);
        CHECK(wait(display, key) == VA_STATUS_SUCCESS);
        CHECK(fake.nvdec_submits == 2);

        fake.hold_wait(3);
        queue(display, picture(session, broken, true));
        fake.await_held_wait();
        {
            std::lock_guard lock(display.mutex);
            CHECK(broken.surface->completed_status() == VA_STATUS_ERROR_DECODING_ERROR);
            VASurfaceStatus status;
            CHECK(broken.surface->query_status(status) == VA_STATUS_SUCCESS && status == VASurfaceRendering);
        }
        fake.release_wait();
        CHECK(wait(display, broken) == VA_STATUS_SUCCESS);
        queue(display, picture(session, depends, false, broken.id));
        CHECK(wait(display, depends) == VA_STATUS_SUCCESS && fake.nvdec_submits == 4);
    }
    CHECK(fake.empty());
}

void check_poisoned_readback()
{
    FakeDrm fake;
    {
        Display display(fake.device());
        auto session = std::make_shared<DecodeSession>(width, height);
        const auto key = target(display), healthy = target(display), dependent = target(display);
        const auto other_slot = target(display), recovery = target(display);
        queue(display, picture(session, key, true));
        CHECK(wait(display, key) == VA_STATUS_SUCCESS);
        queue(display, picture(session, healthy, false, key.id, 0, 1U << 5));
        CHECK(wait(display, healthy) == VA_STATUS_SUCCESS);

        fake.outcome = Outcome::timeout;
        fake.hold_wait(3);
        auto readback = std::async(std::launch::async, [&] {
            {
                std::unique_lock lock(display.mutex);
                CHECK(display.wait(*key.surface, lock, wait_ns) == VA_STATUS_SUCCESS);
                key.surface->cpu_busy = true;
            }
            Buffer image;
            image.bytes.resize(width * height * 3 / 2);
            bool rejected = false;
            try {
                display.download_image(*key.surface, image, width);
            } catch (const std::runtime_error &) {
                rejected = true;
            }
            {
                std::lock_guard lock(display.mutex);
                key.surface->cpu_busy = false;
                display.completed_cpu_access();
            }
            return rejected;
        });
        fake.await_held_wait();
        queue(display, picture(session, dependent, false, key.id));
        CHECK(wait(display, dependent, 0) == VA_STATUS_ERROR_TIMEDOUT);
        fake.outcome = Outcome::success;
        fake.release_wait();
        CHECK(readback.get());
        CHECK(wait(display, key) == VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK(wait(display, dependent) == VA_STATUS_ERROR_OPERATION_FAILED);
        {
            std::lock_guard lock(display.mutex);
            VASurfaceStatus status;
            CHECK(key.surface->failure == VA_STATUS_SUCCESS);
            CHECK(key.surface->query_status(status) == VA_STATUS_ERROR_OPERATION_FAILED &&
                  status == VASurfaceReady);
            auto late = picture(session, dependent, false, key.id);
            CHECK(display.retain_decode_references(late) == VA_STATUS_ERROR_INVALID_SURFACE);
        }
        // Even an inter picture on a healthy slot may need entropy and
        // motion state from the skipped picture.
        queue(display, picture(session, other_slot, false, healthy.id, 5));
        CHECK(wait(display, other_slot) == VA_STATUS_ERROR_DECODING_ERROR);
        CHECK(wait(display, healthy) == VA_STATUS_SUCCESS);
        CHECK(fake.vic_submits == 1 && fake.nvdec_submits == 2);
        queue(display, picture(session, recovery, true));
        CHECK(wait(display, recovery) == VA_STATUS_SUCCESS && fake.nvdec_submits == 3);
    }
    CHECK(fake.empty());
}

} // namespace

int main()
{
    check_generations();
    check_failed_dependency();
    check_poisoned_readback();
}
