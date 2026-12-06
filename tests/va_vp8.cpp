#include "fake_nvdec.hpp"
#include "va_vp8.hpp"
#include "vp8_test_packet.hpp"

#include <limits>
#include <stdexcept>

namespace {
using namespace tegra;
using namespace tegra::test;
using namespace tegra::va;

constexpr unsigned width = 320, height = 240;

template<class T>
VAStatus append(Vp8Input &input, VABufferType type, const T &value)
{
    std::vector<std::byte> bytes(sizeof(T));
    std::memcpy(bytes.data(), &value, sizeof(T));
    return input.append(type, sizeof(T), bytes);
}

template<class Error, class Run>
void reject(Run run)
{
    try {
        run();
        std::abort();
    } catch (const Error &) {}
}

Vp8Input make_input(Vp8TestPicture kind)
{
    const auto raw = vp8_packet(kind);
    const auto parsed = parse_vp8_frame(raw, {width, height});
    VAPictureParameterBufferVP8 picture{};
    picture.frame_width = width;
    picture.frame_height = height;
    picture.last_ref_frame = 200;
    picture.golden_ref_frame = 201;
    picture.alt_ref_frame = 202;
    picture.pic_fields.bits.key_frame = !parsed.key;
    picture.pic_fields.bits.version = parsed.version;
    picture.pic_fields.bits.loop_filter_disable = 1;

    VASliceParameterBufferVP8 slice{};
    slice.slice_data_size = raw.size() - parsed.control.offset;
    slice.slice_data_offset = 3; // An enclosing VA buffer can have a leading region.
    slice.macroblock_offset = 17;
    slice.partition_size[0] = parsed.control.bytes - 3;
    slice.num_of_partitions = parsed.token_count + 1;
    slice.partition_size[1] = parsed.tokens.front().bytes;
    slice.partition_size[8] = 993; // Inactive entries can be stale.
    std::vector<std::byte> payload(slice.slice_data_offset, std::byte{0xcc});
    payload.insert(payload.end(), raw.begin() + parsed.control.offset, raw.end());

    Vp8Input input;
    CHECK(append(input, VAPictureParameterBufferType, picture) == VA_STATUS_SUCCESS);
    CHECK(append(input, VAProbabilityBufferType, VAProbabilityDataBufferVP8{}) == VA_STATUS_SUCCESS);
    CHECK(append(input, VAIQMatrixBufferType, VAIQMatrixBufferVP8{}) == VA_STATUS_SUCCESS);
    CHECK(append(input, VASliceParameterBufferType, slice) == VA_STATUS_SUCCESS);
    CHECK(input.append(VASliceDataBufferType, payload.size(), payload) == VA_STATUS_SUCCESS);
    return input;
}

void check_partition_span()
{
    auto input = make_input(Vp8TestPicture::key);
    const auto ready = input.finish(width, height);
    const auto source = vp8_packet(Vp8TestPicture::key);
    CHECK(ready.frame.key && ready.frame.control.offset == 0 && ready.frame.control.bytes == 13);
    CHECK(ready.frame.tokens.front().offset == 13 && ready.frame.tokens.front().bytes == 1);
    CHECK(ready.partitions == std::vector<std::byte>(source.begin() + 10, source.end()));

    auto invalid = make_input(Vp8TestPicture::hidden_alt);
    invalid.slice->partition_size[1] = 2;
    reject<std::invalid_argument>([&] { invalid.finish(width, height); });
    invalid = make_input(Vp8TestPicture::key);
    invalid.slice->macroblock_offset = std::numeric_limits<std::uint32_t>::max();
    invalid.slice->partition_size[0] = std::numeric_limits<std::uint32_t>::max();
    reject<std::invalid_argument>([&] { invalid.finish(width, height); });
    invalid = make_input(Vp8TestPicture::key);
    invalid.slice->num_of_partitions = 4;
    reject<std::invalid_argument>([&] { invalid.finish(width, height); });
    invalid = make_input(Vp8TestPicture::key);
    invalid.parameters->pic_fields.bits.sharpness_level = 1;
    reject<std::invalid_argument>([&] { invalid.finish(width, height); });
}

void check_explicit_references()
{
    FakeDrm fake;
    {
        NvdecVp8 decoder(fake.device());
        auto initial = make_input(Vp8TestPicture::key).finish(width, height);
        CHECK(initial.references == (std::array<VASurfaceID, 3>{VA_INVALID_SURFACE, VA_INVALID_SURFACE,
                                                                VA_INVALID_SURFACE}));
        std::optional<Vp8Decoded> old = decoder.decode_coded(initial.partitions, initial.frame, {});
        auto partial = make_input(Vp8TestPicture::hidden_alt).finish(width, height);
        CHECK(partial.references == (std::array<VASurfaceID, 3>{201, 202, 200}));
        CHECK(partial.frame.refresh_alternate && !partial.frame.refresh_last);
        const auto old_mapping = fake.binding(0x43c).mapping;
        const auto hidden = decoder.decode_coded(partial.partitions, partial.frame, {&*old, &*old, &*old});
        auto refresh = make_input(Vp8TestPicture::refresh_golden_and_last).finish(width, height);
        const auto current = decoder.decode_coded(refresh.partitions, refresh.frame, {&*old, &hidden, &*old});

        // The client's explicit backing can differ from the raw API's
        // predicted slot contents. Preserve that backing on ambiguity.
        fake.outcome = Outcome::no_status;
        auto failed = make_input(Vp8TestPicture::copy_references).finish(width, height);
        reject<std::runtime_error>([&] { decoder.decode_coded(failed.partitions, failed.frame, {&*old, &*old, &*old}); });
        CHECK(fake.binding(0x430).mapping == old_mapping && fake.binding(0x434).mapping == old_mapping &&
              fake.binding(0x438).mapping == old_mapping);
        CHECK(old->poisoned() && !hidden.poisoned() && !current.poisoned());
        old.reset();
        CHECK(fake.last_job_mapped());
        reject<std::logic_error>([&] { decoder.decode_coded(initial.partitions, initial.frame, {}); });
        CHECK(fake.submits == 4);
    }
    CHECK(fake.empty());
}

} // namespace

int main()
{
    check_partition_span();
    check_explicit_references();
}
