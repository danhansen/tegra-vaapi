#include "va_mpeg4.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#define CHECK(expr) do { if (!(expr)) std::abort(); } while (false)

namespace {

template<class T> void add(tegra::va::Mpeg4Input &input, VABufferType type, const T &record,
                           VAStatus expected = VA_STATUS_SUCCESS)
{
    std::vector<std::byte> bytes(sizeof(T));
    std::memcpy(bytes.data(), &record, sizeof(T));
    CHECK(input.append(type, sizeof(T), bytes) == expected);
}

} // namespace

int main()
{
    using tegra::va::Mpeg4Input;
    using std::byte;
    VAPictureParameterBufferMPEG4 picture{};
    picture.vop_width = 320;
    picture.vop_height = 240;
    picture.quant_precision = 5;
    picture.vop_time_increment_resolution = 24;
    picture.vol_fields.bits.chroma_format = 1;
    picture.vol_fields.bits.obmc_disable = 1;
    picture.vol_fields.bits.resync_marker_disable = 1;

    VASliceParameterBufferMPEG4 slice{};
    slice.slice_data_size = 2;
    slice.slice_data_offset = 1;
    slice.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    slice.macroblock_offset = 3;
    slice.quant_scale = 4;
    const std::vector<byte> payload{byte{0xff}, byte{0xed}, byte{0x42}};

    Mpeg4Input intra;
    add(intra, VAPictureParameterBufferType, picture);
    add(intra, VASliceParameterBufferType, slice);
    CHECK(intra.append(VASliceDataBufferType, 1, payload) == VA_STATUS_SUCCESS);
    const auto key = intra.finish(320, 240);
    const std::vector<byte> expected{byte{0}, byte{0}, byte{1}, byte{0xb6}, byte{0x10}, byte{0x60},
                                     byte{0x8d}, byte{0x42}};
    CHECK(key.vop == expected);
    CHECK(key.picture.time_bits == 5 && key.picture.intra[0] == 16);
    CHECK(key.references[0] == VA_INVALID_SURFACE && key.references[1] == VA_INVALID_SURFACE);

    Mpeg4Input bidirectional;
    picture.vop_fields.bits.vop_coding_type = 2;
    picture.forward_reference_picture = 12;
    picture.backward_reference_picture = 15;
    picture.vop_fcode_forward = 1;
    picture.vop_fcode_backward = 2;
    picture.TRB = 2;
    picture.TRD = 3;
    add(bidirectional, VAPictureParameterBufferType, picture);
    add(bidirectional, VASliceParameterBufferType, slice);
    CHECK(bidirectional.append(VASliceDataBufferType, 1, payload) == VA_STATUS_SUCCESS);
    const auto b = bidirectional.finish(320, 240);
    CHECK(b.picture.past_distance == 2 && b.picture.reference_distance == 3);
    CHECK(b.picture.forward_code == 1 && b.picture.backward_code == 2);
    CHECK(b.references[0] == 12 && b.references[1] == 15);
    CHECK(b.vop.back() == byte{0x42} && (b.vop[b.vop.size()-2] & byte{31}) == byte{13});

    Mpeg4Input partial;
    slice.slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN;
    add(partial, VAPictureParameterBufferType, picture);
    add(partial, VASliceParameterBufferType, slice);
    CHECK(partial.append(VASliceDataBufferType, 1, payload) == VA_STATUS_ERROR_INVALID_PARAMETER);

    Mpeg4Input packetized;
    picture.vol_fields.bits.resync_marker_disable = 0;
    slice.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    slice.slice_data_size = 6;
    const std::vector<byte> packets{byte{0xff}, byte{0xed}, byte{0x42}, byte{0}, byte{0}, byte{0x80}, byte{0x47}};
    add(packetized, VAPictureParameterBufferType, picture);
    add(packetized, VASliceParameterBufferType, slice);
    CHECK(packetized.append(VASliceDataBufferType, 1, packets) == VA_STATUS_SUCCESS);
    const auto resync = packetized.finish(320, 240);
    CHECK(!resync.picture.resync_disabled &&
          std::equal(resync.vop.end() - 4, resync.vop.end(), packets.end() - 4));

    Mpeg4Input partitioned;
    picture.vol_fields.bits.data_partitioned = 1;
    add(partitioned, VAPictureParameterBufferType, picture, VA_STATUS_ERROR_INVALID_PARAMETER);
}
