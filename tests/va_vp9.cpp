#include "va_vp9.hpp"
#include "vp9_header.hpp"

#include <cstring>
#include <stdexcept>

namespace {
using tegra::va::Vp9Input;

void expect(bool matched)
{
    if (!matched)
        throw std::runtime_error("VA VP9 check failed");
}

template<class Run>
void reject(Run run)
{
    try {
        run();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("VA VP9 accepted inconsistent input");
}

template<class Data>
VAStatus append(Vp9Input &input, VABufferType type, const Data &data)
{
    std::vector<std::byte> bytes(sizeof(data));
    std::memcpy(bytes.data(), &data, sizeof(data));
    return input.append(type, sizeof(data), bytes);
}

VADecPictureParameterBufferVP9 picture_parameters()
{
    VADecPictureParameterBufferVP9 p{};
    p.profile = 2;
    p.bit_depth = 10;
    p.frame_width = 854;
    p.frame_height = 480;
    p.frame_header_length_in_bytes = 12;
    p.first_partition_size = 4;
    p.log2_tile_columns = 1;
    auto &f = p.pic_fields.bits;
    f.subsampling_x = f.subsampling_y = 1;
    f.frame_type = 1;
    f.show_frame = 1;
    f.last_ref_frame = f.alt_ref_frame = 7;
    f.golden_ref_frame = 3;
    f.alt_ref_frame_sign_bias = 1;
    p.reference_frames[7] = 91;
    p.reference_frames[3] = 92;
    return p;
}

tegra::Vp9Frame matching_header()
{
    tegra::Vp9Frame f;
    f.key = false;
    f.show_frame = true;
    f.frame_parallel = false;
    f.profile = 2;
    f.depth = 10;
    f.width = 854;
    f.height = 480;
    f.header_bytes = 12;
    f.compressed_bytes = 4;
    f.tile_columns_log2 = 1;
    f.quantizer = 20;
    f.interpolation_filter = 1; // Raw VP9 regular eight-tap maps to VA selector zero.
    f.references = {7, 3, 7};
    f.sign_bias = {false, false, true};
    return f;
}

Vp9Input load(const VADecPictureParameterBufferVP9 &p, VASliceParameterBufferVP9 slice)
{
    Vp9Input input;
    expect(append(input, VAPictureParameterBufferType, p) == VA_STATUS_SUCCESS);
    expect(append(input, VAPictureParameterBufferType, p) == VA_STATUS_ERROR_INVALID_PARAMETER);
    expect(append(input, VASliceParameterBufferType, slice) == VA_STATUS_SUCCESS);
    return input;
}
}

int main()
{
    const auto parameters = picture_parameters();
    VASliceParameterBufferVP9 slice{};
    slice.slice_data_size = 24;
    const std::vector<std::byte> bytes(25, std::byte{0});
    auto input = load(parameters, slice);
    expect(input.references() == std::array<VASurfaceID, 3>{91, 92, 91});
    expect(input.append(VASliceDataBufferType, bytes.size(), bytes) == VA_STATUS_SUCCESS);
    auto job = input.finish(VAProfileVP9Profile2, 854, 480);
    expect(job.packet.size() == 24);
    const auto header = matching_header();
    job.check_header(header);
    auto bad_reference = header;
    bad_reference.references[1] = 7;
    reject([&] { job.check_header(bad_reference); });
    auto bad_filter = header;
    bad_filter.interpolation_filter = 0;
    reject([&] { job.check_header(bad_filter); });

    auto hidden = parameters;
    hidden.pic_fields.bits.show_frame = 0;
    hidden.pic_fields.bits.intra_only = 1;
    hidden.pic_fields.bits.reset_frame_context = 2;
    auto hidden_input = load(hidden, slice);
    expect(hidden_input.references() ==
           std::array<VASurfaceID, 3>{VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE});
    expect(hidden_input.append(VASliceDataBufferType, bytes.size(), bytes) == VA_STATUS_SUCCESS);
    auto hidden_job = hidden_input.finish(VAProfileVP9Profile2, 854, 480);
    auto intra = header;
    intra.intra_only = true;
    intra.show_frame = false;
    intra.reset_context = 2;
    intra.context = 3;
    hidden_job.check_header(intra); // VA reports effective context zero for intra.

    auto control_partition = slice;
    control_partition.slice_data_offset = parameters.frame_header_length_in_bytes;
    auto complete = load(parameters, control_partition);
    expect(complete.append(VASliceDataBufferType, bytes.size(), bytes) == VA_STATUS_SUCCESS);
    complete.finish(VAProfileVP9Profile2, 854, 480).check_header(header);
    --control_partition.slice_data_offset;
    auto misaligned = load(parameters, control_partition);
    expect(misaligned.append(VASliceDataBufferType, bytes.size(), bytes) == VA_STATUS_SUCCESS);
    reject([&] { misaligned.finish(VAProfileVP9Profile2, 854, 480); });

    auto first = slice;
    first.slice_data_size = 4;
    first.slice_data_offset = parameters.frame_header_length_in_bytes;
    first.slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN;
    const std::vector<std::byte> head(4, std::byte{1});
    auto partial = load(parameters, first);
    expect(partial.append(VASliceDataBufferType, head.size(), head) == VA_STATUS_SUCCESS);
    reject([&] { partial.finish(VAProfileVP9Profile2, 854, 480); });
    expect(partial.append(VASliceDataBufferType, head.size(), head) == VA_STATUS_ERROR_INVALID_PARAMETER);

    auto middle = slice;
    middle.slice_data_size = 6;
    middle.slice_data_offset = 2;
    middle.slice_data_flag = VA_SLICE_DATA_FLAG_MIDDLE;
    const std::vector<std::byte> body{std::byte{9}, std::byte{9}, std::byte{2}, std::byte{2},
                                      std::byte{2}, std::byte{2}, std::byte{2}, std::byte{2}};
    auto missing_head = load(parameters, middle);
    expect(missing_head.append(VASliceDataBufferType, body.size(), body) == VA_STATUS_ERROR_INVALID_PARAMETER);
    expect(append(partial, VASliceParameterBufferType, middle) == VA_STATUS_SUCCESS);
    expect(partial.append(VASliceDataBufferType, body.size() - 1,
                          {body.begin(), body.end() - 1}) == VA_STATUS_ERROR_INVALID_PARAMETER);
    expect(partial.append(VASliceDataBufferType, body.size(), body) == VA_STATUS_SUCCESS);
    reject([&] { partial.finish(VAProfileVP9Profile2, 854, 480); });

    auto end = slice;
    end.slice_data_size = 14;
    end.slice_data_flag = VA_SLICE_DATA_FLAG_END;
    const std::vector<std::byte> tail(14, std::byte{3});
    expect(append(partial, VASliceParameterBufferType, end) == VA_STATUS_SUCCESS);
    expect(partial.append(VASliceDataBufferType, tail.size(), tail) == VA_STATUS_SUCCESS);
    expect(append(partial, VASliceParameterBufferType, end) == VA_STATUS_ERROR_INVALID_PARAMETER);
    auto joined = partial.finish(VAProfileVP9Profile2, 854, 480);
    auto expected = head;
    expected.insert(expected.end(), body.begin() + 2, body.end());
    expected.insert(expected.end(), tail.begin(), tail.end());
    expect(joined.packet == expected);
    joined.check_header(header);

    auto large = first;
    large.slice_data_size = tegra::NvdecVp9::max_frame_bytes;
    std::vector<std::byte> maximum(large.slice_data_size);
    auto limited = load(parameters, large);
    expect(limited.append(VASliceDataBufferType, maximum.size(), maximum) == VA_STATUS_SUCCESS);
    expect(append(limited, VASliceParameterBufferType, end) == VA_STATUS_SUCCESS);
    expect(limited.append(VASliceDataBufferType, tail.size(), tail) == VA_STATUS_ERROR_INVALID_PARAMETER);
    reject([&] { limited.finish(VAProfileVP9Profile2, 854, 480); });

    auto twelve = parameters;
    twelve.bit_depth = 12;
    auto extended = load(twelve, slice);
    expect(extended.append(VASliceDataBufferType, bytes.size(), bytes) == VA_STATUS_SUCCESS);
    auto job12 = extended.finish(VAProfileVP9Profile2, 854, 480);
    reject([&] { job12.check_header(header); });
    auto header12 = header;
    header12.depth = 12;
    job12.check_header(header12);

    auto fourteen = twelve;
    fourteen.bit_depth = 14;
    auto unsupported = load(fourteen, slice);
    expect(unsupported.append(VASliceDataBufferType, bytes.size(), bytes) == VA_STATUS_SUCCESS);
    reject([&] { unsupported.finish(VAProfileVP9Profile2, 854, 480); });
}
