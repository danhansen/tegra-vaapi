#include "fake_nvdec.hpp"
#include "hevc_cqp_fixtures.hpp"
#include "rbsp.hpp"
#include "va_state.hpp"
#include "vp9_header.hpp"

#include <cstdio>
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
        CHECK(fake.nvdec_submits == 2);

        // Completion can wake waiters before the worker releases the job's
        // references. Starting the next job proves that cleanup has finished.
        fake.hold_wait(3);
        queue(display, picture(session, hidden, false, next.id, 0, 1U << 5, false));
        fake.await_held_wait();
        CHECK(retired.expired());
        fake.release_wait();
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

void check_context_replacement()
{
    FakeDrm fake;
    {
        Display display(fake.device());
        auto first = std::make_shared<DecodeSession>(width, height);
        const auto replacement = std::make_shared<DecodeSession>(width, height);
        const auto independent = std::make_shared<DecodeSession>(width, height);
        const auto key = target(display), before = target(display), after = target(display);
        const auto other = target(display), rejected = target(display);
        fake.hold_wait(1);
        queue(display, picture(first, key, true));
        fake.await_held_wait();
        queue(display, picture(first, before, false, key.id));
        {
            std::lock_guard lock(display.mutex);
            auto inter = picture(replacement, rejected, false, before.id);
            CHECK(display.retain_decode_references(inter) == VA_STATUS_SUCCESS);
            CHECK(enqueue(display, inter) == VA_STATUS_ERROR_INVALID_SURFACE);
            first->vp9->context.reset();
            first.reset();
        }
        queue(display, picture(replacement, after, false, before.id));
        queue(display, picture(independent, other, true));
        {
            std::lock_guard lock(display.mutex);
            auto inter = picture(replacement, rejected, false, after.id);
            inter.vp9->parameters->reference_frames[1] = other.id;
            inter.vp9->parameters->pic_fields.bits.golden_ref_frame = 1;
            CHECK(display.retain_decode_references(inter) == VA_STATUS_SUCCESS);
            CHECK(enqueue(display, inter) == VA_STATUS_ERROR_INVALID_SURFACE);
        }
        fake.release_wait();
        CHECK(wait(display, after) == VA_STATUS_SUCCESS);
        CHECK(wait(display, other) == VA_STATUS_SUCCESS);
        CHECK(fake.nvdec_submits == 4);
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

void check_imported_output(bool timeout)
{
    FakeDrm fake;
    {
        Display display(fake.device());
        auto session = std::make_shared<DecodeSession>(width, height);
        const auto dest = target(display);
        auto &surface = *dest.surface;
        surface.sharing = Surface::Sharing::imported;
        const auto luma = display.allocate(surface.layout);
        const auto chroma = display.allocate({width, height, 768});
        surface.backing = luma;
        surface.split = Surface::SplitPlanes{{width, height, 512, 4096, 8192}, 768, chroma};

        // Pause the detile when injecting a timeout on the following copy.
        // On success pause the copy itself to verify its fence gates readiness.
        fake.hold_wait(timeout ? 2 : 3);
        queue(display, picture(session, dest, true));
        fake.await_held_wait();
        CHECK(wait(display, dest, 0) == VA_STATUS_ERROR_TIMEDOUT);
        {
            std::lock_guard lock(display.mutex);
            CHECK(!surface.resident && !surface.tiled);
        }
        if (timeout)
            fake.outcome = Outcome::timeout;
        fake.release_wait();
        CHECK(wait(display, dest) == (timeout ? VA_STATUS_ERROR_DECODING_ERROR : VA_STATUS_SUCCESS));
        CHECK(fake.nvdec_submits == 1 && fake.vic_submits == 2);
        CHECK(surface.backing == luma && surface.split->chroma == chroma);
        CHECK(surface.tiled.has_value() == !timeout);
        CHECK(luma->poisoned() == timeout && chroma->poisoned() == timeout);
    }
    CHECK(fake.empty());
}

void check_vic_plane_storage(Pixel420 format, bool transpose, bool imported = false)
{
    FakeDrm fake;
    {
        Display display(fake.device());
        const auto source = target(display), output = target(display);
        source.surface->format = output.surface->format = format;
        source.surface->layout = {322, 242, 768};
        output.surface->layout = {160, 122, 512};
        if (!imported) {
            source.surface->layout.align_plane_rows();
            output.surface->layout.align_plane_rows();
            CHECK(source.surface->layout.size() == 768U * (248 + 124));
            CHECK(output.surface->layout.size() == 512U * (128 + 64));
        }
        const auto &in = source.surface->layout;
        const auto &out = output.surface->layout;
        source.surface->backing = display.allocate(in);
        constexpr std::byte preserved{0xa5}, y_sample{0x60}, uv_sample{0x80};
        if (imported) {
            source.surface->sharing = output.surface->sharing = Surface::Sharing::imported;
            source.surface->imported_linear = output.surface->imported_linear = true;
            output.surface->backing = std::make_shared<GemBuffer>(display.device, out.size() + 4096);
            auto source_map = source.surface->backing->map_cpu();
            source_map.data()[0] = y_sample;
            source_map.data()[in.uv_offset()] = uv_sample;
            source_map.finish();
            auto target_map = output.surface->backing->map_cpu();
            std::fill_n(target_map.data(), output.surface->backing->size(), preserved);
            target_map.finish();
        }

        fake.hold_wait(1);
        {
            std::lock_guard lock(display.mutex);
            Picture copy;
            copy.source = source.surface;
            copy.destination = output.surface;
            copy.transform.transpose = transpose;
            CHECK(display.enqueue(copy) == VA_STATUS_SUCCESS);
        }
        fake.await_held_wait();
        CHECK(fake.binding(0x1204).offset == 768U * 248);
        CHECK(fake.binding(0x724).offset == 512U * 128);
        const auto config = fake.read_binding(0x708, vic42_config_size);
        const auto field = [&](unsigned offset, unsigned shift) {
            std::uint64_t word = 0;
            for (unsigned i = 0; i < 8; ++i)
                word |= std::uint64_t(std::to_integer<unsigned>(config.at(offset + i))) << (8 * i);
            return (word >> shift) & 0x3fff;
        };
        // Visible geometry controls scaling. Plane geometry describes
        // separately backed rows available to the engine.
        CHECK(field(0xd0, 46) == 241);
        CHECK(field(0xd8, 14) == 247 && field(0xd8, 46) == 123);
        if (transpose) {
            CHECK(field(0x20, 32) == 121 && field(0x20, 46) == 159);
            CHECK(field(0x28, 0) == 127 && field(0x28, 14) == 255);
            CHECK(field(0x28, 32) == 63 && field(0x28, 46) == 127);
        } else {
            CHECK(field(0x20, 32) == 159 && field(0x20, 46) == 121);
            CHECK(field(0x28, 14) == 127 && field(0x28, 46) == 63);
        }
        if (imported) {
            CHECK(fake.read_binding(0x1200, 1).front() == y_sample);
            CHECK(fake.read_binding(0x1204, 1).front() == uv_sample);
            fake.write_binding_byte(0x720, 0, y_sample);
            fake.write_binding_byte(0x724, 0, uv_sample);
            fake.write_binding_byte(0x724, out.stride * (out.height / 2), uv_sample);
        }
        fake.release_wait();
        CHECK(wait(display, output) == VA_STATUS_SUCCESS);
        CHECK(fake.submits == 1 && fake.vic_submits == 1);
        if (imported) {
            auto output_map = output.surface->backing->map_cpu();
            CHECK(output_map.data()[0] == y_sample);
            CHECK(output_map.data()[out.uv_offset()] == uv_sample);
            CHECK(output_map.data()[out.width * 2] == preserved);
            CHECK(output_map.data()[out.size()] == preserved);
            output_map.finish();
        }
    }
    CHECK(fake.empty());
}

void check_imported_vpp_alias()
{
    FakeDrm fake;
    {
        Display display(fake.device());
        const auto source = target(display), output = target(display);
        source.surface->layout = output.surface->layout = {318, 242, 768};
        source.surface->format = output.surface->format = Pixel420::p010;
        source.surface->sharing = output.surface->sharing = Surface::Sharing::imported;
        source.surface->imported_linear = output.surface->imported_linear = true;
        source.surface->backing = output.surface->backing = display.allocate(source.surface->layout);
        {
            std::lock_guard lock(display.mutex);
            Picture copy;
            copy.source = source.surface;
            copy.destination = output.surface;
            CHECK(display.enqueue(copy) == VA_STATUS_SUCCESS);
        }
        CHECK(wait(display, output) == VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK(fake.submits == 0);
    }
    CHECK(fake.empty());
}

void check_imported_vpp_timeout()
{
    constexpr std::byte sentinel{0xa5};
    FakeDrm fake;
    {
        Display display(fake.device());
        const auto source = target(display), output = target(display);
        for (const auto &surface : {source.surface, output.surface}) {
            surface->layout = {318, 242, 768};
            surface->format = Pixel420::p012;
            surface->sharing = Surface::Sharing::imported;
            surface->imported_linear = true;
            surface->backing = std::make_shared<GemBuffer>(display.device, 512 + 768 * 242);
            auto chroma = std::make_shared<GemBuffer>(display.device, 768 + 1024 * 121);
            surface->split = Surface::SplitPlanes{{318, 242, 768, 256, 512}, 1024, chroma};
            for (const auto &buffer : {surface->backing, chroma}) {
                auto map = buffer->map_cpu();
                std::fill_n(map.data(), buffer->size(), sentinel);
                map.finish();
            }
        }
        fake.outcome = Outcome::timeout;
        {
            std::lock_guard lock(display.mutex);
            Picture copy;
            copy.source = source.surface;
            copy.destination = output.surface;
            CHECK(display.enqueue(copy) == VA_STATUS_SUCCESS);
        }
        CHECK(wait(display, output) == VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK(fake.submits == 1 && fake.vic_submits == 1);
        for (const auto &surface : {source.surface, output.surface}) {
            for (const auto &buffer : {surface->backing, surface->split->chroma}) {
                CHECK(!buffer->poisoned());
                auto map = buffer->map_cpu();
                CHECK(std::all_of(map.data(), map.data() + buffer->size(),
                                  [](std::byte byte) { return byte == sentinel; }));
                map.finish();
            }
        }
    }
    CHECK(fake.empty());
}

void check_jpeg_decode_recovery()
{
    FakeDrm fake(/*enable_nvjpg=*/true);
    {
        Display display(fake.device());
        CHECK(display.jpeg_available);
        auto context = std::make_shared<Picture>();
        context->profile = VAProfileJPEGBaseline;
        context->decode = std::make_shared<DecodeSession>(16, 16);

        const auto jpeg_surface = [&] {
            auto surface = target(display);
            surface.surface->layout = {16, 16, 256};
            return surface;
        };
        const auto submit = [&](const Target &surface, unsigned quantizer) {
            context->destination = surface.surface;
            auto &input = context->jpeg.emplace();
            auto &params = input.picture.emplace();
            params.picture_width = params.picture_height = 16;
            params.num_components = 3;
            auto &scan = input.scan.emplace();
            scan.num_components = 3;
            scan.num_mcus = 1;
            scan.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
            input.packet = {std::byte{0x28}, std::byte{0xa2}, std::byte{0x8a}, std::byte{0x00}};
            scan.slice_data_size = input.packet.size();
            for (unsigned i = 0; i < 3; ++i) {
                const auto sampling = static_cast<unsigned char>(i == 0 ? 2 : 1);
                const auto table = static_cast<unsigned char>(i != 0);
                params.components[i] = {static_cast<unsigned char>(i), sampling, sampling, table};
                scan.components[i] = {static_cast<unsigned char>(i), table, table};
            }
            if (quantizer) {
                auto &quant = input.quant.emplace();
                for (unsigned i = 0; i < 2; ++i) {
                    quant.load_quantiser_table[i] = 1;
                    std::fill_n(quant.quantiser_table[i], 64, quantizer + i);
                }
            }
            CHECK(display.enqueue_jpeg_decode(*context) == VA_STATUS_SUCCESS);
            context->jpeg.reset();
        };
        const auto verify_pixels = [](const Target &surface) {
            const auto &layout = surface.surface->layout;
            CHECK(surface.surface->backing && !surface.surface->poisoned());
            const auto pixels = surface.surface->backing->map_cpu(GemBuffer::CpuAccess::read);
            for (unsigned plane = 0; plane < 2; ++plane) {
                const auto *start = pixels.data() + (plane ? layout.uv_offset() : layout.luma_offset);
                for (unsigned row = 0; row < (layout.height >> plane); ++row) {
                    const auto *line = start + row * layout.stride;
                    CHECK(std::all_of(line, line + layout.width, [](std::byte value) { return value == std::byte{128}; }));
                }
            }
        };

        std::unique_lock lock(display.mutex);
        const auto first = jpeg_surface();
        submit(first, 7);
        CHECK(display.wait(*first.surface, lock, wait_ns) == VA_STATUS_SUCCESS);
        verify_pixels(first);
        CHECK(context->decode->jpeg_tables && context->decode->jpeg_tables->quant[0]->front() == 7);

        for (const auto failure : {Outcome::failed_submit, Outcome::timeout, Outcome::no_status,
                                   Outcome::short_jpeg_scan, Outcome::macroblock_error}) {
            const auto failed = jpeg_surface();
            const auto submits = fake.submits.load(), waits = fake.waits.load();
            fake.outcome = failure;
            submit(failed, 21);
            CHECK(display.wait(*failed.surface, lock, wait_ns) == VA_STATUS_ERROR_DECODING_ERROR);
            CHECK(!failed.surface->backing && !failed.surface->tiled);
            CHECK(fake.last_job_unmapped());
            CHECK(fake.submits == submits + 1 && fake.waits == waits + unsigned(failure != Outcome::failed_submit));
            CHECK(context->decode->jpeg_tables->quant[0]->front() == 7);
            Picture copy;
            copy.source = failed.surface;
            copy.destination = jpeg_surface().surface;
            CHECK(display.enqueue(copy) == VA_STATUS_ERROR_OPERATION_FAILED);

            fake.outcome = Outcome::success;
            submit(failed, 0); // An abbreviated JPEG must reuse the last good tables.
            CHECK(display.wait(*failed.surface, lock, wait_ns) == VA_STATUS_SUCCESS);
            verify_pixels(failed);
            CHECK((fake.jpeg_quantizers() == std::array<unsigned char, 2>{7, 8}));
            CHECK(context->decode->jpeg_tables->quant[0]->front() == 7);
            CHECK(context->decode->jpeg_tables->quant[1]->front() == 8);
        }
        CHECK(fake.submits == 11 && fake.vic_submits == 0 && fake.nvdec_submits == 0);
    }
    CHECK(fake.empty());
}

void check_jpeg_encode_recovery(bool shared_input)
{
    FakeDrm fake(/*enable_nvjpg=*/true);
    {
        Display display(fake.device());
        CHECK(display.jpeg_available);
        auto context = std::make_shared<Picture>();
        context->profile = VAProfileJPEGBaseline;
        context->encode = std::make_shared<EncodeSession>(16, 16);

        const auto source = target(display);
        source.surface->layout = {16, 16, 256};
        if (shared_input)
            source.surface->sharing = Surface::Sharing::exported_linear;
        source.surface->backing = display.allocate(source.surface->layout);
        context->destination = source.surface;
        auto coded = std::make_shared<Buffer>();
        coded->type = VAEncCodedBufferType;
        coded->owner = context;
        coded->element_size = 1024;
        const auto coded_id = display.buffers.insert(coded);

        auto &input = context->jpeg_encode.emplace();
        auto &params = input.picture.emplace();
        params.reconstructed_picture = VA_INVALID_SURFACE;
        params.picture_width = params.picture_height = 16;
        params.coded_buf = coded_id;
        params.sample_bit_depth = 8;
        params.num_scan = 1;
        params.num_components = 3;
        params.quality = 75;
        params.pic_flags.bits.huffman = 1;
        params.pic_flags.bits.interleaved = 1;
        auto &scan = input.scan.emplace();
        scan.num_components = 3;
        for (unsigned i = 0; i < 3; ++i) {
            params.component_id[i] = scan.components[i].component_selector = i;
            params.quantiser_table_selector[i] = scan.components[i].dc_table_selector =
                scan.components[i].ac_table_selector = (i != 0);
        }

        // A pending VP9 decode can coexist with JPEG encoding of a private
        // input. A shared input must wait because its backing may alias.
        const auto decoded = target(display);
        fake.hold_wait(1);
        queue(display, picture(std::make_shared<DecodeSession>(width, height), decoded, true));
        fake.await_held_wait();
        std::unique_lock lock(display.mutex);
        const auto encode = [&] {
            CHECK(display.enqueue_jpeg_encode(*context) == VA_STATUS_SUCCESS);
            return display.wait_coded(*coded, lock, wait_ns);
        };
        const auto packet = [&] {
            CHECK(coded->segment.size && coded->segment.buf);
            const auto *data = static_cast<const std::byte *>(coded->segment.buf);
            return std::vector<std::byte>(data, data + coded->segment.size);
        };

        CHECK(display.enqueue_jpeg_encode(*context) == VA_STATUS_SUCCESS);
        CHECK(display.wait_coded(*coded, lock, shared_input ? 10'000'000 : wait_ns) ==
              (shared_input ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_SUCCESS));
        fake.release_wait();
        CHECK(display.wait(*decoded.surface, lock, wait_ns) == VA_STATUS_SUCCESS);
        CHECK(display.wait_coded(*coded, lock, wait_ns) == VA_STATUS_SUCCESS);
        const auto original = packet();
        const auto image = parse_baseline_jpeg(original);
        CHECK(image.width == 16 && image.height == 16 && image.sampling == JpegSampling::yuv420);

        for (const auto failure : {Outcome::failed_submit, Outcome::timeout, Outcome::no_status}) {
            const auto submits = fake.submits.load(), waits = fake.waits.load();
            fake.outcome = failure;
            CHECK(encode() == VA_STATUS_ERROR_ENCODING_ERROR);
            CHECK(!coded->segment.buf && !coded->segment.size);
            const bool unresolved_input = !shared_input && failure != Outcome::no_status;
            CHECK(fake.last_job_unmapped() && source.surface->poisoned() == unresolved_input);
            if (unresolved_input)
                source.surface->backing = display.allocate(source.surface->layout);
            CHECK(fake.submits == submits + 1 && fake.waits == waits + unsigned(failure != Outcome::failed_submit));

            fake.outcome = Outcome::success;
            CHECK(encode() == VA_STATUS_SUCCESS && packet() == original);
        }
        CHECK(fake.submits == 8 && fake.vic_submits == 0 && fake.nvdec_submits == 1);
    }
    CHECK(fake.empty());
}

void check_vp9_encode_recovery(unsigned mode)
{
    const bool bitrate = mode == VA_RC_CBR || mode == VA_RC_VBR;
    FakeDrm fake;
    {
        Display display(fake.device());
        auto context = std::make_shared<Picture>();
        context->profile = VAProfileVP9Profile0;
        context->encode = std::make_shared<EncodeSession>(width, height, mode);

        const auto source = target(display), first = target(display), failed = target(display);
        const auto healthy = target(display), key = target(display), inter = target(display);
        source.surface->backing = display.allocate(source.surface->layout);
        context->destination = source.surface;
        auto coded = std::make_shared<Buffer>();
        coded->type = VAEncCodedBufferType;
        coded->owner = context;
        coded->element_size = 1024;
        const auto coded_id = display.buffers.insert(coded);

        const auto submit = [&](const Target &destination, VASurfaceID reference = VA_INVALID_SURFACE) {
            auto &input = context->vp9_encode.emplace();
            const bool keyframe = reference == VA_INVALID_SURFACE;
            if (keyframe) {
                auto &sequence = input.sequence.emplace();
                sequence.max_frame_width = width;
                sequence.max_frame_height = height;
                sequence.intra_period = 4;
                if (bitrate) {
                    sequence.bits_per_second = 400'000;
                    auto &rate = input.rate_control.emplace();
                    rate.bits_per_second = sequence.bits_per_second;
                    rate.target_percentage = mode == VA_RC_VBR ? 60 : 100;
                }
            }
            auto &params = input.picture.emplace();
            params.frame_width_src = params.frame_width_dst = width;
            params.frame_height_src = params.frame_height_dst = height;
            params.reconstructed_frame = destination.id;
            params.coded_buf = coded_id;
            params.refresh_frame_flags = 0xff;
            params.luma_ac_qindex = 80;
            params.filter_level = 11;
            params.pic_flags.bits.show_frame = 1;
            params.pic_flags.bits.frame_type = !keyframe;
            params.ref_flags.bits.ref_frame_ctrl_l0 = !keyframe;
            std::fill(std::begin(params.reference_frames), std::end(params.reference_frames), VA_INVALID_SURFACE);
            params.reference_frames[0] = reference;
            const auto result = display.enqueue_vp9_encode(*context);
            context->vp9_encode.reset();
            return result;
        };

        std::unique_lock lock(display.mutex);
        CHECK(submit(first) == VA_STATUS_SUCCESS);
        CHECK(display.wait_coded(*coded, lock, wait_ns) == VA_STATUS_SUCCESS);
        CHECK(coded->segment.size && coded->segment.buf);
        const auto *first_bytes = static_cast<const std::byte *>(coded->segment.buf);
        const std::vector<std::byte> first_packet(first_bytes, first_bytes + coded->segment.size);
        const auto controller_identity = [&] {
            return reinterpret_cast<std::uintptr_t>(context->encode->vp9_rate_control.get());
        };
        const auto first_controller = controller_identity();
        CHECK(bool(first_controller) == bitrate && fake.submits == 2);
        CHECK(submit(healthy) == VA_STATUS_SUCCESS);
        CHECK(display.wait_coded(*coded, lock, wait_ns) == VA_STATUS_SUCCESS);
        CHECK(controller_identity() == first_controller && fake.submits == 4);

        fake.fail_next_nvenc(Outcome::timeout);
        CHECK(submit(failed, healthy.id) == VA_STATUS_SUCCESS);
        CHECK(display.wait_coded(*coded, lock, wait_ns) == VA_STATUS_ERROR_ENCODING_ERROR);
        CHECK(!coded->segment.size && !coded->segment.buf);
        CHECK(display.wait(*failed.surface, lock, wait_ns) == VA_STATUS_ERROR_ENCODING_ERROR);
        CHECK(!failed.surface->tiled);
        CHECK(healthy.surface->tiled && healthy.surface->tiled->poisoned());
        CHECK(first.surface->tiled && !first.surface->tiled->poisoned());
        CHECK(submit(inter, failed.id) == VA_STATUS_ERROR_INVALID_SURFACE && fake.submits == 6);
        CHECK(controller_identity() == first_controller);

        CHECK(submit(key) == VA_STATUS_SUCCESS);
        CHECK(display.wait_coded(*coded, lock, wait_ns) == VA_STATUS_SUCCESS);
        CHECK(coded->segment.size == first_packet.size() && coded->segment.buf);
        const auto *recovered_bytes = static_cast<const std::byte *>(coded->segment.buf);
        CHECK(std::equal(first_packet.begin(), first_packet.end(), recovered_bytes));
        const auto recovered_controller = controller_identity();
        CHECK(bitrate ? recovered_controller && recovered_controller != first_controller : !recovered_controller);
        CHECK(key.surface->tiled && !key.surface->tiled->poisoned());
        CHECK(submit(inter, key.id) == VA_STATUS_SUCCESS);
        CHECK(display.wait_coded(*coded, lock, wait_ns) == VA_STATUS_SUCCESS);
        CHECK(coded->segment.size && coded->segment.buf && fake.submits == 10);
        CHECK(inter.surface->tiled && !inter.surface->tiled->poisoned());
        CHECK(controller_identity() == recovered_controller);
    }
    CHECK(fake.empty());
}

void check_hevc_main10_staging(unsigned visible_height, bool imported = false)
{
    constexpr unsigned visible_width = 854;
    constexpr Nv12Layout coded_layout{864, 480, 1792};
    constexpr unsigned vic_output_luma = 0x720, vic_input_luma = 0x1200, vic_input_chroma = 0x1204;
    constexpr std::array<std::byte, 2> last_luma{std::byte{0x40}, std::byte{0x81}};
    constexpr std::array<std::byte, 4> last_uv{
        std::byte{0x80}, std::byte{0x23}, std::byte{0xc0}, std::byte{0xab},
    };
    const bool bottom_padding = visible_height < coded_layout.height;
    const Nv12Layout source_layout{visible_width, visible_height, coded_layout.stride};

    FakeDrm fake;
    {
        Display display(fake.device());
        const auto source = target(display);
        const auto reconstructed = target(display);
        source.surface->layout = source_layout;
        source.surface->format = Pixel420::p010;
        source.surface->backing = display.allocate(source_layout);
        reconstructed.surface->layout = coded_layout;
        reconstructed.surface->format = Pixel420::p010;
        constexpr std::byte sentinel{0x9a};
        if (imported) {
            source.surface->sharing = reconstructed.surface->sharing = Surface::Sharing::imported;
            source.surface->imported_linear = reconstructed.surface->imported_linear = true;
            const Nv12Layout split{visible_width, visible_height, source_layout.stride, 0, 512};
            auto chroma = std::make_shared<GemBuffer>(display.device, 512 + 2048 * (visible_height / 2));
            source.surface->split = Surface::SplitPlanes{split, 2048, std::move(chroma)};
            reconstructed.surface->layout.height = visible_height;
            const auto &layout = reconstructed.surface->layout;
            reconstructed.surface->backing = std::make_shared<GemBuffer>(display.device, layout.size() + 4096);
            auto mapped = reconstructed.surface->backing->map_cpu();
            std::fill_n(mapped.data(), reconstructed.surface->backing->size(), sentinel);
            mapped.finish();
        }
        {
            auto map = source.surface->backing->map_cpu();
            auto *last_y_row = map.data() + (visible_height - 1) * source_layout.stride;
            std::copy(last_luma.begin(), last_luma.end(), last_y_row + 2 * visible_width - last_luma.size());
            if (imported) {
                const auto &split = *source.surface->split;
                auto chroma = split.chroma->map_cpu();
                auto *last_uv_row = chroma.data() + split.layout.chroma_offset +
                                    (visible_height / 2 - 1) * split.chroma_pitch;
                std::copy(last_uv.begin(), last_uv.end(), last_uv_row + 2 * visible_width - last_uv.size());
                chroma.finish();
            } else {
                auto *last_uv_row = map.data() + source_layout.uv_offset() +
                                    (visible_height / 2 - 1) * source_layout.stride;
                std::copy(last_uv.begin(), last_uv.end(), last_uv_row + 2 * visible_width - last_uv.size());
            }
            map.finish();
        }

        auto context = std::make_shared<Picture>();
        context->profile = VAProfileHEVCMain10;
        context->encode = std::make_shared<EncodeSession>(coded_layout.width, coded_layout.height);
        context->destination = source.surface;
        auto buffer = std::make_shared<Buffer>();
        buffer->type = VAEncCodedBufferType;
        buffer->owner = context;
        buffer->element_size = 1024;
        auto &input = context->hevc_encode.emplace();
        auto &seq = input.sequence.emplace();
        seq.general_profile_idc = 2;
        seq.general_level_idc = 90;
        seq.pic_width_in_luma_samples = coded_layout.width;
        seq.pic_height_in_luma_samples = coded_layout.height;
        seq.intra_period = seq.intra_idr_period = 8;
        seq.ip_period = 1;
        seq.seq_fields.bits.chroma_format_idc = 1;
        seq.seq_fields.bits.bit_depth_luma_minus8 = seq.seq_fields.bits.bit_depth_chroma_minus8 = 2;
        seq.seq_fields.bits.amp_enabled_flag = seq.seq_fields.bits.sample_adaptive_offset_enabled_flag = 1;
        seq.log2_diff_max_min_luma_coding_block_size = 2;
        seq.log2_diff_max_min_transform_block_size = 3;
        seq.max_transform_hierarchy_depth_intra = seq.max_transform_hierarchy_depth_inter = 3;

        auto &pic = input.picture.emplace();
        pic.decoded_curr_pic.picture_id = reconstructed.id;
        pic.coded_buf = display.buffers.insert(buffer);
        pic.pic_init_qp = 25;
        pic.nal_unit_type = 19;
        pic.pic_fields.bits.coding_type = 1;
        pic.pic_fields.bits.idr_pic_flag = pic.pic_fields.bits.reference_pic_flag = 1;
        pic.pic_fields.bits.transform_skip_enabled_flag = 1;
        for (auto &reference : pic.reference_frames)
            reference.picture_id = VA_INVALID_SURFACE;
        auto &slice = input.slice.emplace();
        slice.slice_type = 2;
        slice.num_ctu_in_slice = (coded_layout.width / 32) * (coded_layout.height / 32);
        slice.slice_fields.bits.last_slice_of_pic_flag = 1;
        slice.slice_fields.bits.slice_sao_luma_flag = slice.slice_fields.bits.slice_sao_chroma_flag = 1;

        fake.hold_wait(1);
        {
            std::lock_guard lock(display.mutex);
            CHECK(display.enqueue_hevc_encode(*context) == VA_STATUS_SUCCESS);
        }
        fake.await_held_wait();
        CHECK(fake.vic_submits == 1);
        CHECK(fake.binding(vic_output_luma).flags ==
              (bottom_padding ? DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT : 0));
        if (bottom_padding) {
            CHECK(fake.binding(vic_input_chroma).offset == coded_layout.uv_offset());
            const auto luma = fake.read_binding(vic_input_luma, coded_layout.luma_size());
            const auto chroma = fake.read_binding(vic_input_chroma, coded_layout.luma_size() / 2);
            const auto check_row_end = [](const auto &plane, const auto &sample, unsigned width,
                                          std::size_t row_offset) {
                const auto end = plane.begin() + row_offset + 2 * width;
                CHECK(std::equal(sample.begin(), sample.end(), end - sample.size()));
            };
            check_row_end(luma, last_luma, visible_width, (visible_height - 1) * coded_layout.stride);
            check_row_end(chroma, last_uv, visible_width, (visible_height / 2 - 1) * coded_layout.stride);
            check_row_end(luma, last_luma, coded_layout.width, (coded_layout.height - 1) * coded_layout.stride);
            check_row_end(chroma, last_uv, coded_layout.width, (coded_layout.height / 2 - 1) * coded_layout.stride);
        }
        fake.release_wait();

        std::unique_lock lock(display.mutex);
        const auto foreign = reconstructed.surface->backing;
        CHECK(display.wait_coded(*buffer, lock, wait_ns) == VA_STATUS_SUCCESS);
        CHECK(buffer->segment.size > 0);
        CHECK(fake.vic_submits == (bottom_padding ? 1U : 2U) + unsigned(imported));
        CHECK(fake.submits == fake.vic_submits + 1);
        if (imported) {
            const auto &layout = reconstructed.surface->layout;
            const auto check_projection = [&] {
                CHECK(reconstructed.surface->backing == foreign);
                CHECK(reconstructed.surface->tiled && reconstructed.surface->tiled->hevc_reconstruction);
                CHECK(fake.binding(0x724).offset == coded_layout.uv_offset());
                auto readback = foreign->map_cpu();
                CHECK(readback.data()[0] == std::byte{0});
                CHECK(readback.data()[layout.uv_offset()] == std::byte{0});
                CHECK(readback.data()[2 * layout.width] == sentinel);
                CHECK(readback.data()[layout.size()] == sentinel);
                readback.finish();
            };
            check_projection();

            // Read-only PRIME export changes the sharing policy for an
            // existing projection. The caller still owns its backing.
            reconstructed.surface->sharing = Surface::Sharing::exported_projection;
            CHECK(display.enqueue_hevc_encode(*context) == VA_STATUS_SUCCESS);
            CHECK(display.wait_coded(*buffer, lock, wait_ns) == VA_STATUS_SUCCESS);
            CHECK(buffer->segment.size > 0 && buffer->segment.buf);
            CHECK(fake.vic_submits == 4 && fake.submits == 6);
            check_projection();

            // Reuse the coded buffer and imported reconstruction. The
            // timeout must not publish the previous packet as this result.
            const auto prior = reconstructed.surface->tiled->hevc_reconstruction;
            fake.fail_next_nvenc(Outcome::timeout);
            CHECK(display.enqueue_hevc_encode(*context) == VA_STATUS_SUCCESS);
            CHECK(display.wait_coded(*buffer, lock, wait_ns) == VA_STATUS_ERROR_ENCODING_ERROR);
            CHECK(!buffer->segment.size && !buffer->segment.buf);
            CHECK(display.wait(*reconstructed.surface, lock, wait_ns) == VA_STATUS_ERROR_ENCODING_ERROR);
            CHECK(reconstructed.surface->backing == foreign && !foreign->poisoned());
            CHECK(reconstructed.surface->tiled->hevc_reconstruction == prior);
            CHECK(fake.vic_submits == 5 && fake.submits == 8);

            const auto idr_picture = pic;
            const auto idr_slice = slice;
            const auto dependent = target(display);
            dependent.surface->layout = coded_layout;
            dependent.surface->format = Pixel420::p010;
            pic.decoded_curr_pic = {dependent.id, 1, 0, {}};
            pic.nal_unit_type = 1;
            pic.pic_fields.bits.coding_type = 2;
            pic.pic_fields.bits.idr_pic_flag = 0;
            for (unsigned slot = 0; slot < 15; ++slot)
                slice.ref_pic_list0[slot].picture_id = slice.ref_pic_list1[slot].picture_id = VA_INVALID_SURFACE;
            pic.reference_frames[0] = slice.ref_pic_list0[0] = {reconstructed.id, 0, 0, {}};
            slice.slice_type = 1;
            CHECK(display.enqueue_hevc_encode(*context) == VA_STATUS_ERROR_INVALID_SURFACE);
            CHECK(fake.submits == 8);
            pic = idr_picture;
            slice = idr_slice;

            // A fresh IDR replaces the retired encoder on the same VA context.
            CHECK(display.enqueue_hevc_encode(*context) == VA_STATUS_SUCCESS);
            CHECK(display.wait_coded(*buffer, lock, wait_ns) == VA_STATUS_SUCCESS);
            CHECK(buffer->segment.size > 0 && buffer->segment.buf);
            CHECK(display.wait(*reconstructed.surface, lock, wait_ns) == VA_STATUS_SUCCESS);
            CHECK(reconstructed.surface->tiled->hevc_reconstruction != prior);
            CHECK(fake.vic_submits == 7 && fake.submits == 11);
            check_projection();
        }
    }
    CHECK(fake.empty());
}

void check_hevc_packed_cqp(bool high_depth)
{
    using namespace tegra::test::hevc_cqp;
    const auto headers = high_depth ? bytes(main10) : bytes(main_headers);
    const auto wrong_depth = high_depth ? bytes(main_headers) : bytes(main10);
    auto changed_headers = headers;
    changed_headers.insert(changed_headers.begin(), std::byte{0});
    auto idr = high_depth ? bytes(main10_idr) : bytes(main_idr);
    auto predicted = high_depth ? bytes(main10_p) : bytes(main_p);
    FakeDrm fake;
    fake.set_hevc_slices(idr, predicted);

    // The captured native PPS is based at QP26. Stock FFmpeg uses QP24,
    // 12-bit POC, and the same POC -1 reference written inline.
    idr.at(7) = std::byte{0xe0};
    predicted.at(7) = std::byte{0x00};
    predicted.at(8) = std::byte{0x97};
    predicted.at(9) = std::byte{0xde};

    {
        Display display(fake.device());
        constexpr unsigned coded_width = 864, coded_height = 480;
        const unsigned pitch = high_depth ? 1792 : 1024;
        const auto source = target(display), first = target(display), next = target(display), refresh = target(display);
        for (const auto &surface : {source.surface, first.surface, next.surface, refresh.surface}) {
            surface->format = high_depth ? Pixel420::p010 : Pixel420::nv12;
            surface->layout = {coded_width, coded_height, pitch};
        }
        source.surface->layout.width = 854;
        source.surface->backing = display.allocate(source.surface->layout);
        auto context = std::make_shared<Picture>();
        context->profile = high_depth ? VAProfileHEVCMain10 : VAProfileHEVCMain;
        context->encode = std::make_shared<EncodeSession>(coded_width, coded_height);
        context->packed_headers = VA_ENC_PACKED_HEADER_SEQUENCE;
        context->destination = source.surface;

        const auto submit = [&](const Target &destination, unsigned poc,
                                const std::vector<std::byte> *sequence_headers, VAStatus expected) {
            auto coded = std::make_shared<Buffer>();
            coded->type = VAEncCodedBufferType;
            coded->owner = context;
            coded->element_size = 1024;
            auto &input = context->hevc_encode.emplace();
            if (!poc) {
                auto &seq = input.sequence.emplace();
                seq.general_profile_idc = high_depth ? 2 : 1;
                seq.general_level_idc = 90;
                seq.pic_width_in_luma_samples = coded_width;
                seq.pic_height_in_luma_samples = coded_height;
                seq.intra_period = seq.intra_idr_period = 4;
                seq.ip_period = 1;
                seq.seq_fields.bits.chroma_format_idc = 1;
                seq.seq_fields.bits.bit_depth_luma_minus8 = seq.seq_fields.bits.bit_depth_chroma_minus8 = high_depth ? 2 : 0;
                seq.seq_fields.bits.amp_enabled_flag = seq.seq_fields.bits.sample_adaptive_offset_enabled_flag = 1;
                seq.log2_min_luma_coding_block_size_minus3 = 1;
                seq.log2_diff_max_min_luma_coding_block_size = 1;
                seq.log2_diff_max_min_transform_block_size = 3;
                seq.max_transform_hierarchy_depth_intra = seq.max_transform_hierarchy_depth_inter = 3;
            }
            if (sequence_headers) {
                VAEncPackedHeaderParameterBuffer params{};
                params.type = VAEncPackedHeaderSequence;
                params.bit_length = sequence_headers->size() * 8;
                params.has_emulation_bytes = 1;
                std::vector<std::byte> record(sizeof(params));
                std::memcpy(record.data(), &params, record.size());
                CHECK(input.append(VAEncPackedHeaderParameterBufferType, record.size(), record,
                                   context->packed_headers) == VA_STATUS_SUCCESS);
                CHECK(input.append(VAEncPackedHeaderDataBufferType, sequence_headers->size(), *sequence_headers,
                                   context->packed_headers) == VA_STATUS_SUCCESS);
            }

            auto &pic = input.picture.emplace();
            pic.decoded_curr_pic = {destination.id, static_cast<int>(poc), 0, {}};
            pic.coded_buf = display.buffers.insert(coded);
            pic.pic_init_qp = 24;
            pic.nal_unit_type = poc ? 1 : 19;
            pic.pic_fields.bits.coding_type = poc ? 2 : 1;
            pic.pic_fields.bits.idr_pic_flag = !poc;
            pic.pic_fields.bits.reference_pic_flag = pic.pic_fields.bits.transform_skip_enabled_flag = 1;
            pic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1;
            auto &slice = input.slice.emplace();
            slice.slice_type = poc ? 1 : 2;
            slice.num_ctu_in_slice = coded_width / 32 * (coded_height / 32);
            slice.slice_fields.bits.last_slice_of_pic_flag = 1;
            slice.slice_fields.bits.slice_sao_luma_flag = slice.slice_fields.bits.slice_sao_chroma_flag = 1;
            for (unsigned slot = 0; slot < 15; ++slot)
                pic.reference_frames[slot].picture_id = slice.ref_pic_list0[slot].picture_id =
                    slice.ref_pic_list1[slot].picture_id = VA_INVALID_SURFACE;
            if (poc)
                pic.reference_frames[0] = slice.ref_pic_list0[0] = {first.id, 0, 0, {}};

            CHECK(display.enqueue_hevc_encode(*context) == expected);
            context->hevc_encode.reset();
            return coded;
        };
        const auto verify = [](const Buffer &coded, const std::vector<std::byte> &expected) {
            const auto *data = static_cast<const std::byte *>(coded.segment.buf);
            CHECK(coded.segment.size == expected.size());
            CHECK(std::equal(expected.begin(), expected.end(), data));
        };

        std::unique_lock lock(display.mutex);
        submit(first, 0, nullptr, VA_STATUS_ERROR_INVALID_PARAMETER);
        submit(first, 0, &wrong_depth, VA_STATUS_ERROR_INVALID_PARAMETER);
        source.surface->layout.width = 852;
        submit(first, 0, &headers, VA_STATUS_ERROR_INVALID_PARAMETER);
        source.surface->layout.width = 854;
        CHECK(fake.submits == 0);

        auto first_coded = submit(first, 0, &headers, VA_STATUS_SUCCESS);
        submit(next, 1, &changed_headers, VA_STATUS_ERROR_INVALID_PARAMETER);
        auto next_coded = submit(next, 1, nullptr, VA_STATUS_SUCCESS);
        // Replace the context's cached headers before the worker can read
        // either earlier picture. Each queued IDR owns its own snapshot.
        auto refreshed_coded = submit(refresh, 0, &changed_headers, VA_STATUS_SUCCESS);
        context.reset();
        CHECK(display.wait_coded(*first_coded, lock, wait_ns) == VA_STATUS_SUCCESS);
        CHECK(display.wait_coded(*next_coded, lock, wait_ns) == VA_STATUS_SUCCESS);
        CHECK(display.wait_coded(*refreshed_coded, lock, wait_ns) == VA_STATUS_SUCCESS);

        auto first_packet = headers;
        first_packet.insert(first_packet.end(), idr.begin(), idr.end());
        changed_headers.insert(changed_headers.end(), idr.begin(), idr.end());
        verify(*first_coded, first_packet);
        verify(*next_coded, predicted);
        verify(*refreshed_coded, changed_headers);
        CHECK(fake.submits == fake.vic_submits + 3);
    }
    CHECK(fake.empty());
}

#ifdef TEGRA_EXPERIMENTAL_HEVC_B
void check_hevc_past_anchor_readback()
{
    constexpr unsigned coded_height = 256;
    FakeDrm fake;
    {
        Display display(fake.device());
        const auto source = target(display), past = target(display), future = target(display), b = target(display);
        for (auto surface : {source.surface, past.surface, future.surface, b.surface})
            surface->layout.height = coded_height;
        auto context = std::make_shared<Picture>();
        context->profile = VAProfileHEVCMain;
        context->encode = std::make_shared<EncodeSession>(width, coded_height);
        context->destination = source.surface;
        auto &seq = context->hevc_encode_sequence.emplace();
        seq.general_profile_idc = 1;
        seq.general_level_idc = 120;
        seq.pic_width_in_luma_samples = width;
        seq.pic_height_in_luma_samples = coded_height;
        seq.intra_period = seq.intra_idr_period = 8;
        seq.ip_period = 3;
        seq.seq_fields.bits.chroma_format_idc = 1;
        seq.seq_fields.bits.amp_enabled_flag = seq.seq_fields.bits.sample_adaptive_offset_enabled_flag = 1;
        seq.log2_diff_max_min_luma_coding_block_size = 2;
        seq.log2_diff_max_min_transform_block_size = 3;
        seq.max_transform_hierarchy_depth_intra = seq.max_transform_hierarchy_depth_inter = 3;

        const auto submit = [&](const Target &dest, unsigned poc, bool bidirectional, std::size_t capacity = 1024) {
            auto coded = std::make_shared<Buffer>();
            coded->type = VAEncCodedBufferType;
            coded->owner = context;
            coded->element_size = capacity;
            auto &input = context->hevc_encode.emplace();
            auto &pic = input.picture.emplace();
            pic.decoded_curr_pic = {dest.id, static_cast<int>(poc), 0, {}};
            pic.coded_buf = display.buffers.insert(coded);
            pic.pic_init_qp = 25;
            pic.nal_unit_type = bidirectional ? 0 : poc ? 1 : 19;
            pic.pic_fields.bits.coding_type = bidirectional ? 3 : poc ? 2 : 1;
            pic.pic_fields.bits.idr_pic_flag = poc == 0;
            pic.pic_fields.bits.reference_pic_flag = !bidirectional;
            pic.pic_fields.bits.transform_skip_enabled_flag = 1;
            auto &slice = input.slice.emplace();
            slice.slice_type = bidirectional ? 0 : poc ? 1 : 2;
            slice.num_ctu_in_slice = width / 32 * (coded_height / 32);
            slice.slice_fields.bits.last_slice_of_pic_flag = 1;
            slice.slice_fields.bits.slice_sao_luma_flag = slice.slice_fields.bits.slice_sao_chroma_flag = 1;
            for (unsigned i = 0; i < 15; ++i)
                pic.reference_frames[i].picture_id = slice.ref_pic_list0[i].picture_id =
                    slice.ref_pic_list1[i].picture_id = VA_INVALID_SURFACE;
            if (poc)
                pic.reference_frames[0] = slice.ref_pic_list0[0] = {past.id, 0, 0, {}};
            if (bidirectional)
                pic.reference_frames[1] = slice.ref_pic_list1[0] = {future.id, 3, 0, {}};
            CHECK(display.enqueue_hevc_encode(*context) == VA_STATUS_SUCCESS);
            return coded;
        };
        std::unique_lock lock(display.mutex);
        const auto first_vic = fake.vic_submits.load();
        CHECK(display.wait_coded(*submit(past, 0, false), lock, wait_ns) == VA_STATUS_SUCCESS);
        const auto idr_vic_jobs = fake.vic_submits.load() - first_vic;
        CHECK(display.wait_coded(*submit(future, 3, false), lock, wait_ns) == VA_STATUS_SUCCESS);
        const auto anchor_jobs = fake.submits.load();
        past.surface->cpu_busy = true;
        const auto output = submit(b, 1, true);
        const auto while_busy = display.wait_coded(*output, lock, 100'000'000);
        if (while_busy != VA_STATUS_ERROR_TIMEDOUT) {
            std::fprintf(stderr, "B-picture completed with status %d while its past anchor was busy\n", while_busy);
            std::abort();
        }
        CHECK(fake.submits == anchor_jobs);
        past.surface->cpu_busy = false;
        display.completed_cpu_access();
        CHECK(display.wait_coded(*output, lock, wait_ns) == VA_STATUS_SUCCESS);
        CHECK(fake.submits > anchor_jobs && output->segment.size == 7);

        const auto overflow = target(display);
        overflow.surface->layout.height = coded_height;
        overflow.surface->sharing = Surface::Sharing::imported;
        const auto external = display.allocate(overflow.surface->layout);
        overflow.surface->backing = external;
        external->map_cpu().data()[0] = std::byte{0x5a};
        const auto before_overflow = fake.vic_submits.load();
        const auto short_buffer = submit(overflow, 0, false, 1);
        CHECK(display.wait_coded(*short_buffer, lock, wait_ns) == VA_STATUS_ERROR_NOT_ENOUGH_BUFFER);
        const auto reconstruction_result = display.wait(*overflow.surface, lock, wait_ns);
        if (reconstruction_result != VA_STATUS_ERROR_NOT_ENOUGH_BUFFER) {
            std::fprintf(stderr, "coded overflow reconstruction returned status %d\n", reconstruction_result);
            std::abort();
        }
        CHECK(!short_buffer->segment.size && !short_buffer->segment.buf);
        CHECK(short_buffer->segment.status == VA_CODED_BUF_STATUS_FRAME_SIZE_OVERFLOW);
        CHECK(!overflow.surface->tiled && overflow.surface->backing == external);
        CHECK(external->map_cpu().data()[0] == std::byte{0x5a});
        CHECK(fake.vic_submits == before_overflow + idr_vic_jobs);
        CHECK(display.wait_coded(*submit(past, 0, false), lock, wait_ns) == VA_STATUS_SUCCESS);
    }
    CHECK(fake.empty());
}
#endif

void queue_avc_decode(Display &display, const std::shared_ptr<DecodeSession> &session,
                      const Target &destination, const Target *reference = nullptr)
{
    Picture pic;
    pic.profile = VAProfileH264Main;
    pic.decode = session;
    pic.destination = destination.surface;
    pic.destination_id = destination.id;
    H264DecodeData data;
    data.max_references = 1;
    data.picture.idr = !reference;
    data.picture.frame_number = reference ? 1 : 0;
    if (reference) {
        VAPictureH264 record{};
        record.picture_id = reference->id;
        record.flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
        data.references.push_back(record);
        pic.retained.push_back({reference->surface, reference->surface->scheduled, reference->id});
    }
    const std::array header{std::byte(reference ? 0x41 : 0x65), std::byte{0x80}};
    H264Slices slices(64, 2);
    slices.append(SlicePiece::complete, header.data(), header.size(), 0, header.size());
    data.stream = slices.finish();
    CHECK(display.enqueue_h264(pic, std::move(data)) == VA_STATUS_SUCCESS);
}

#ifdef DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT
void check_h264_early_vic_publication(Outcome outcome)
{
    FakeDrm fake;
    {
        Display display(fake.device());
        const auto session = std::make_shared<DecodeSession>(width, height);
        const auto key = target(display), decoded = target(display), output = target(display);
        fake.hold_wait(1);
        {
            std::lock_guard lock(display.mutex);
            queue_avc_decode(display, session, key);
        }
        fake.await_held_wait();
        {
            std::lock_guard lock(display.mutex);
            queue_avc_decode(display, session, decoded, &key);
            Picture copy;
            copy.source = decoded.surface;
            copy.destination = output.surface;
            CHECK(display.enqueue(copy) == VA_STATUS_SUCCESS);
        }
        CHECK(wait(display, output, 0) == VA_STATUS_ERROR_TIMEDOUT);
        fake.fail_next_nvdec(outcome);
        fake.release_wait();

        const bool success = outcome == Outcome::success;
        CHECK(wait(display, decoded) == (success ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR));
        const auto result = wait(display, output);
        CHECK(success ? result == VA_STATUS_SUCCESS : result != VA_STATUS_SUCCESS);
        CHECK(wait(display, key) == (outcome == Outcome::statistics_only
                                     ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS));
        CHECK(fake.nvdec_submits == 2 && fake.vic_submits == 1 && fake.early_vic_waits == 1);
        CHECK(bool(decoded.surface->resident) == success);
        CHECK(bool(decoded.surface->tiled) == success);
        CHECK(bool(output.surface->backing) == success);
    }
    CHECK(fake.empty());
}
#endif

// A decode held at its fence must not stall an independent private AVC
// encode. Reusing that destination or a shared source preserves FIFO order.
void check_mixed_avc(bool use_decoded_source, bool shared_source, bool fail_decode, unsigned hevc_depth = 0)
{
    FakeDrm fake;
    {
        Display display(fake.device());
        const auto decoded = target(display), input = target(display), reconstructed = target(display);
        input.surface->backing = display.allocate(input.surface->layout);
        if (shared_source)
            input.surface->sharing = Surface::Sharing::exported_linear;
        auto dec = std::make_shared<DecodeSession>(width, height);
        fake.hold_wait(1);
        if (fail_decode)
            fake.fail_next_nvdec(Outcome::firmware_error_only);
        {
            std::lock_guard lock(display.mutex);
            if (hevc_depth) {
                Picture pic;
                pic.profile = hevc_depth == 10 ? VAProfileHEVCMain10 : VAProfileHEVCMain;
                pic.decode = dec;
                pic.destination = decoded.surface;
                pic.destination_id = decoded.id;
                if (hevc_depth == 10) {
                    decoded.surface->format = Pixel420::p010;
                    decoded.surface->layout.stride = 768;
                }
                HevcDecodeData data;
                data.sequence.width = width;
                data.sequence.height = height;
                data.sequence.depth = hevc_depth;
                data.stream = {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                               std::byte{38}, std::byte{1}, std::byte{0xac}, std::byte{0x80}};
                CHECK(display.enqueue_hevc(pic, std::move(data)) == VA_STATUS_SUCCESS);
            } else {
                queue_avc_decode(display, dec, decoded);
            }
        }
        fake.await_held_wait();
        auto enc = std::make_shared<Picture>();
        enc->profile = VAProfileH264Main;
        enc->encode = std::make_shared<EncodeSession>(width, height);
        enc->destination = use_decoded_source ? decoded.surface : input.surface;
        auto coded = std::make_shared<Buffer>();
        coded->type = VAEncCodedBufferType;
        coded->element_size = 4096;
        coded->owner = enc;
        auto &params = enc->h264_encode.emplace();
        auto &seq = params.sequence.emplace();
        seq.level_idc = 21;
        seq.intra_period = seq.intra_idr_period = seq.ip_period = 1;
        seq.max_num_ref_frames = 1;
        seq.picture_width_in_mbs = width / 16;
        seq.picture_height_in_mbs = height / 16;
        seq.seq_fields.bits.chroma_format_idc = seq.seq_fields.bits.frame_mbs_only_flag = 1;
        seq.seq_fields.bits.direct_8x8_inference_flag = 1;
        seq.seq_fields.bits.log2_max_frame_num_minus4 = seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 4;
        auto &pic = params.picture.emplace();
        pic.CurrPic.picture_id = reconstructed.id;
        pic.coded_buf = display.buffers.insert(coded);
        pic.pic_init_qp = 26;
        pic.pic_fields.bits.idr_pic_flag = pic.pic_fields.bits.reference_pic_flag = 1;
        pic.pic_fields.bits.entropy_coding_mode_flag = pic.pic_fields.bits.deblocking_filter_control_present_flag = 1;
        for (auto &ref : pic.ReferenceFrames)
            ref.picture_id = VA_INVALID_SURFACE;
        auto &slice = params.slice.emplace();
        slice.num_macroblocks = width * height / 256;
        slice.macroblock_info = VA_INVALID_ID;
        slice.slice_type = 2;
        slice.slice_qp_delta = -1;
        for (auto &ref : slice.RefPicList0)
            ref.picture_id = VA_INVALID_SURFACE;
        for (auto &ref : slice.RefPicList1)
            ref.picture_id = VA_INVALID_SURFACE;
        {
            std::unique_lock lock(display.mutex);
            CHECK(display.enqueue_encode(*enc) == VA_STATUS_SUCCESS);
            const bool independent = !use_decoded_source && !shared_source;
            const auto status = display.wait_coded(*coded, lock, independent ? 2'000'000'000 : 10'000'000);
            CHECK(status == (independent ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_TIMEDOUT));
            CHECK(fake.submits == fake.nvdec_submits + fake.vic_submits + unsigned(independent));
        }
        fake.release_wait();
        CHECK((wait(display, decoded) == VA_STATUS_SUCCESS) == !fail_decode);
        CHECK((wait(display, reconstructed) == VA_STATUS_SUCCESS) == !(use_decoded_source && fail_decode));
        if (!hevc_depth && !use_decoded_source && !shared_source && !fail_decode) {
            Picture scale;
            scale.source = decoded.surface;
            scale.destination = input.surface;
            {
                std::lock_guard lock(display.mutex);
                CHECK(display.enqueue(scale) == VA_STATUS_SUCCESS);
            }
            CHECK(wait(display, input) == VA_STATUS_SUCCESS);
            CHECK(input.surface->tiled && input.surface->tiled->h264_prepared && !input.surface->backing);
        }
    }
    CHECK(fake.empty());
}

void check_hevc_multiview_worker(Outcome outcome)
{
    FakeDrm fake;
    {
        Display display(fake.device());
        const auto session = std::make_shared<DecodeSession>(width, height);
        const auto left = target(display), right = target(display);
        const auto next_left = target(display), next_right = target(display);
        for (const auto &surface : {left.surface, right.surface, next_left.surface, next_right.surface}) {
            surface->format = Pixel420::p010;
            surface->layout.stride = 768;
        }
        const auto pair = [] {
            HevcMultiviewData data{};
            for (auto &sequence : data.sequences) {
                sequence.width = width;
                sequence.height = height;
                sequence.depth = 10;
                sequence.poc_bits = 11;
            }
            data.enhancement = {1, 1, true, false, false};
            data.max_one_active_ref_layer = true;
            data.pictures[1].idr = false;
            data.pictures[1].cra = true;
            data.streams[0] = {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                               std::byte{40}, std::byte{1}, std::byte{0xac}, std::byte{0x80}};
            Rbsp bits;
            bits.bit(true);
            bits.bit(false);
            bits.ue(1); // PPS 1.
            bits.ue(1); // P slice.
            bits.bits(0, 11);
            bits.bit(false); // Inline temporal RPS with no entries.
            bits.ue(0);
            bits.ue(0);
            bits.bit(false);
            bits.bits(0, 2); // SAO.
            bits.bit(false); // Keep one default active L0 reference.
            bits.finish(data.streams[1], {42, 9});
            data.streams[1].push_back(std::byte{0x80});
            return data;
        };
        fake.hold_wait(1);
        {
            std::lock_guard lock(display.mutex);
            CHECK(display.enqueue_hevc_multiview(session, {left.id, left.id}, {}, pair()) ==
                  VA_STATUS_ERROR_INVALID_SURFACE);
            CHECK(display.enqueue_hevc_multiview(session, {left.id, right.id}, {}, pair()) ==
                  VA_STATUS_SUCCESS);
            Picture single;
            single.decode = session;
            CHECK(display.enqueue_hevc(single, {}) == VA_STATUS_ERROR_INVALID_CONTEXT);
        }
        fake.await_held_wait();
        CHECK(wait(display, left, 0) == VA_STATUS_ERROR_TIMEDOUT);
        CHECK(wait(display, right, 0) == VA_STATUS_ERROR_TIMEDOUT);
        if (outcome == Outcome::success) {
            auto next = pair();
            for (unsigned layer = 0; layer < 2; ++layer) {
                auto &picture = next.pictures[layer];
                picture.idr = picture.cra = false;
                picture.poc = 1;
                Rbsp bits;
                bits.bit(true); // First slice.
                bits.ue(layer); // PPS.
                bits.ue(1); // P slice.
                bits.bits(1, next.sequences[layer].poc_bits);
                bits.bit(false); // Inline temporal RPS.
                bits.ue(1);
                bits.ue(0);
                bits.ue(0);
                bits.bit(true); // Use POC 0.
                bits.bit(false); // Disable temporal MVP.
                bits.bits(0, 2);
                bits.bit(false); // Keep the default active count.
                auto &stream = next.streams[layer];
                stream.clear();
                bits.finish(stream, {2, 1 + 8 * layer});
                stream.push_back(std::byte{0x80});
            }
            std::lock_guard lock(display.mutex);
            const std::array<std::vector<VASurfaceID>, 2> references{{{left.id}, {right.id}}};
            CHECK(display.enqueue_hevc_multiview(session, {next_left.id, next_right.id}, references,
                                                std::move(next)) == VA_STATUS_SUCCESS);
        }
        fake.fail_next_nvdec(outcome);
        fake.release_wait(2);
        fake.await_held_wait();
        // A completed base must not become visible before the dependent result.
        CHECK(wait(display, left, 0) == VA_STATUS_ERROR_TIMEDOUT);
        CHECK(wait(display, right, 0) == VA_STATUS_ERROR_TIMEDOUT);
        fake.release_wait();

        const bool success = outcome == Outcome::success;
        const auto expected = success ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR;
        CHECK(wait(display, left) == expected && wait(display, right) == expected);
        CHECK(bool(left.surface->tiled) == success && bool(right.surface->tiled) == success);
        if (success) {
            CHECK(left.surface->resident != right.surface->resident);
            CHECK(left.surface->tiled->pixels != right.surface->tiled->pixels);
            CHECK(wait(display, next_left) == VA_STATUS_SUCCESS && wait(display, next_right) == VA_STATUS_SUCCESS);
        }
        CHECK(!left.surface->pending && !right.surface->pending && fake.nvdec_submits == (success ? 4 : 2));
    }
    CHECK(fake.empty());
}

void check_vp9_incomplete_status()
{
    FakeDrm fake;
    {
        Display display(fake.device());
        const auto session = std::make_shared<DecodeSession>(width, height);
        const auto key = target(display), failed = target(display), retry = target(display);
        queue(display, picture(session, key, true));
        CHECK(wait(display, key) == VA_STATUS_SUCCESS);

        fake.outcome = Outcome::statistics_only;
        queue(display, picture(session, failed, false, key.id));
        CHECK(wait(display, failed) == VA_STATUS_ERROR_DECODING_ERROR);
        CHECK(wait(display, key) == VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK(fake.last_job_mapped() && fake.nvdec_submits == 2);

        fake.outcome = Outcome::success;
        queue(display, picture(session, retry, true));
        CHECK(wait(display, retry) == VA_STATUS_ERROR_DECODING_ERROR && fake.nvdec_submits == 2);
        const auto replacement = std::make_shared<DecodeSession>(width, height);
        queue(display, picture(replacement, retry, true));
        CHECK(wait(display, retry) == VA_STATUS_SUCCESS && fake.nvdec_submits == 3);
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

Mpeg2DecodeData mpeg2_picture(Mpeg2Structure structure, unsigned type, bool first,
                             VASurfaceID reference = VA_INVALID_SURFACE)
{
    const std::array slice{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{1}, std::byte{0x22}};
    Mpeg2Picture params;
    params.width = width;
    params.height = height;
    params.structure = structure;
    params.type = type;
    params.frame_pred_frame_dct = structure == Mpeg2Structure::frame;
    params.f_code.fill(15);
    params.intra.fill(16);
    params.non_intra.fill(16);
    return {params, mpeg2_slice_stream({{slice.data(), slice.size()}}),
            {reference, VA_INVALID_SURFACE}, 0, first, std::nullopt};
}

void check_mpeg2_field_lifetime()
{
    FakeDrm fake;
    {
        Display display(fake.device());
        auto context = std::make_shared<Picture>();
        context->decode = std::make_shared<DecodeSession>(width, height);
        const auto context_id = display.contexts.insert(context);
        const auto pair = target(display), abandoned = target(display), failed = target(display);
        const auto submit = [&](const Target &dest, Mpeg2DecodeData data) {
            std::lock_guard lock(display.mutex);
            context->destination = dest.surface;
            context->destination_id = dest.id;
            const auto result = display.enqueue_mpeg2(*context, std::move(data));
            if (result != VA_STATUS_SUCCESS)
                context->field.reset();
            context->reset();
            return result;
        };

        CHECK(submit(pair, mpeg2_picture(Mpeg2Structure::top, 1, true)) == VA_STATUS_SUCCESS);
        CHECK(wait(display, pair, 0) == VA_STATUS_ERROR_SURFACE_BUSY);
        {
            std::lock_guard lock(display.mutex);
            VASurfaceStatus status;
            CHECK(pair.surface->query_status(status) == VA_STATUS_SUCCESS && status == VASurfaceRendering);
            CHECK(!pair.surface->scheduled && fake.nvdec_submits == 0);
            Picture other;
            other.decode = std::make_shared<DecodeSession>(width, height);
            other.destination = pair.surface;
            other.destination_id = pair.id;
            CHECK(display.enqueue_mpeg2(other, mpeg2_picture(Mpeg2Structure::frame, 1, false)) ==
                  VA_STATUS_ERROR_SURFACE_BUSY);
            Picture copy;
            copy.source = pair.surface;
            copy.destination = abandoned.surface;
            CHECK(display.enqueue(copy) == VA_STATUS_ERROR_OPERATION_FAILED);
        }

        fake.hold_wait(2);
        CHECK(submit(pair, mpeg2_picture(Mpeg2Structure::bottom, 2, false, pair.id)) == VA_STATUS_SUCCESS);
        fake.await_held_wait();
        CHECK(wait(display, pair, 0) == VA_STATUS_ERROR_TIMEDOUT);
        {
            std::lock_guard lock(display.mutex);
            CHECK(!pair.surface->resident && fake.nvdec_submits == 2);
        }
        fake.release_wait();
        CHECK(wait(display, pair) == VA_STATUS_SUCCESS);
        CHECK(pair.surface->tiled && pair.surface->tiled->mpeg2);

        fake.hold_wait(3);
        CHECK(submit(failed, mpeg2_picture(Mpeg2Structure::top, 1, true)) == VA_STATUS_SUCCESS);
        CHECK(submit(failed, mpeg2_picture(Mpeg2Structure::bottom, 2, false)) == VA_STATUS_SUCCESS);
        fake.await_held_wait();
        fake.outcome = Outcome::macroblock_error;
        fake.release_wait();
        CHECK(wait(display, failed) == VA_STATUS_ERROR_DECODING_ERROR);
        CHECK(!failed.surface->resident && fake.nvdec_submits == 4);
        fake.outcome = Outcome::success;

        CHECK(submit(abandoned, mpeg2_picture(Mpeg2Structure::bottom, 1, true)) == VA_STATUS_SUCCESS);
        CHECK(submit(abandoned, mpeg2_picture(Mpeg2Structure::bottom, 2, false)) ==
              VA_STATUS_ERROR_INVALID_PARAMETER);
        CHECK(wait(display, abandoned, 0) == VA_STATUS_ERROR_DECODING_ERROR);
        CHECK(submit(abandoned, mpeg2_picture(Mpeg2Structure::top, 1, true)) == VA_STATUS_SUCCESS);
        {
            std::lock_guard lock(display.mutex);
            CHECK(display.contexts.remove(context_id) == context);
            context.reset();
        }
        CHECK(wait(display, abandoned, 0) == VA_STATUS_ERROR_DECODING_ERROR);
        CHECK(fake.nvdec_submits == 4);
    }
    CHECK(fake.empty());
}

void check_queued_read_before_field_pair()
{
    FakeDrm fake;
    {
        Display display(fake.device());
        auto vp9 = std::make_shared<DecodeSession>(width, height);
        const auto source = target(display), blocker = target(display), output = target(display);
        queue(display, picture(vp9, source, true));
        CHECK(wait(display, source) == VA_STATUS_SUCCESS);

        fake.hold_wait(fake.submits + 1);
        queue(display, picture(vp9, blocker, true));
        fake.await_held_wait();
        Picture fields;
        fields.decode = std::make_shared<DecodeSession>(width, height);
        const auto submit = [&](Mpeg2DecodeData data) {
            fields.destination = source.surface;
            fields.destination_id = source.id;
            const auto result = display.enqueue_mpeg2(fields, std::move(data));
            if (result != VA_STATUS_SUCCESS)
                fields.field.reset();
            fields.reset();
            return result;
        };

        VAStatus first;
        VAStatus reservation_status;
        {
            std::lock_guard lock(display.mutex);
            Picture copy;
            copy.source = source.surface;
            copy.destination = output.surface;
            CHECK(display.enqueue(copy) == VA_STATUS_SUCCESS);
            first = submit(mpeg2_picture(Mpeg2Structure::top, 1, true));
            reservation_status = source.surface->completed_status();
        }
        fake.release_wait();
        CHECK(wait(display, output) == VA_STATUS_SUCCESS);
        CHECK(first == VA_STATUS_SUCCESS && reservation_status == VA_STATUS_ERROR_SURFACE_BUSY);
        {
            std::lock_guard lock(display.mutex);
            CHECK(submit(mpeg2_picture(Mpeg2Structure::bottom, 2, false)) == VA_STATUS_SUCCESS);
        }
        CHECK(wait(display, source) == VA_STATUS_SUCCESS);
        CHECK(fake.nvdec_submits == 4 && fake.vic_submits >= 1);
    }
    CHECK(fake.empty());
}

} // namespace

int main()
{
    check_mixed_avc(false, false, false);
    check_mixed_avc(true, false, false);
    check_mixed_avc(false, true, false);
    check_mixed_avc(false, false, true);
    check_mixed_avc(true, false, true);
    for (unsigned depth : {8U, 10U}) {
        check_mixed_avc(false, false, false, depth);
        check_mixed_avc(false, true, false, depth);
        check_mixed_avc(false, false, true, depth);
    }
    check_mixed_avc(true, false, true, 8);

    check_generations();
    check_context_replacement();
    check_failed_dependency();
#ifdef DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT
    check_h264_early_vic_publication(Outcome::success);
    check_h264_early_vic_publication(Outcome::statistics_only);
    check_h264_early_vic_publication(Outcome::firmware_error_only);
#endif
    check_hevc_multiview_worker(Outcome::success);
    check_hevc_multiview_worker(Outcome::firmware_error_only);
    check_vp9_incomplete_status();
    check_poisoned_readback();
    check_vic_plane_storage(Pixel420::p010, false);
    check_vic_plane_storage(Pixel420::p012, true);
    check_vic_plane_storage(Pixel420::p010, false, true);
    check_imported_vpp_alias();
    check_imported_vpp_timeout();
    check_vp9_encode_recovery(VA_RC_CQP);
    if (Vp9RateControl::available()) {
        check_vp9_encode_recovery(VA_RC_CBR);
        check_vp9_encode_recovery(VA_RC_VBR);
    }
    check_jpeg_encode_recovery(false);
    check_jpeg_encode_recovery(true);
    check_jpeg_decode_recovery();
    check_hevc_main10_staging(478);
    check_hevc_main10_staging(480);
    check_hevc_main10_staging(478, true);
    check_hevc_packed_cqp(false);
    check_hevc_packed_cqp(true);
#ifdef TEGRA_EXPERIMENTAL_HEVC_B
    check_hevc_past_anchor_readback();
#endif
    check_imported_output(false);
    check_imported_output(true);
    check_mpeg2_field_lifetime();
    check_queued_read_before_field_pair();
}
