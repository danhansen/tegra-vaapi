#include "va_mpeg2.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#define CHECK(expr) do { if (!(expr)) std::abort(); } while (false)

namespace {

template<class T>
std::vector<std::byte> serialize(const T *source, std::size_t count = 1)
{
    std::vector<std::byte> data(sizeof(T) * count);
    std::memcpy(data.data(), source, data.size());
    return data;
}

template<class F> void rejects(F test)
{
    try {
        test();
    } catch (const std::invalid_argument &) {
        return;
    }
    std::abort();
}

} // namespace

int main()
{
    using tegra::va::Mpeg2Input;
    using std::byte;
    VAPictureParameterBufferMPEG2 picture{};
    picture.horizontal_size = 320;
    picture.vertical_size = 240;
    picture.picture_coding_type = 3;
    picture.f_code = 0x1234;
    picture.forward_reference_picture = 17;
    picture.backward_reference_picture = 23;
    auto &flags = picture.picture_coding_extension.bits;
    flags.picture_structure = 3;
    flags.progressive_frame = flags.frame_pred_frame_dct = 1;

    VAIQMatrixBufferMPEG2 matrices{};
    matrices.load_intra_quantiser_matrix = matrices.load_non_intra_quantiser_matrix = 1;
    matrices.load_chroma_intra_quantiser_matrix = matrices.load_chroma_non_intra_quantiser_matrix = 1;
    for (unsigned i = 0; i < 64; ++i) {
        matrices.intra_quantiser_matrix[i] = matrices.chroma_intra_quantiser_matrix[i] = i + 8;
        matrices.non_intra_quantiser_matrix[i] = matrices.chroma_non_intra_quantiser_matrix[i] = i + 16;
    }

    std::array<VASliceParameterBufferMPEG2, 2> slices{};
    for (unsigned i = 0; i < slices.size(); ++i) {
        slices[i].slice_data_size = 6;
        slices[i].slice_data_offset = 1 + 6 * i;
        slices[i].slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        slices[i].macroblock_offset = 38;
        slices[i].quantiser_scale_code = 4;
        slices[i].slice_vertical_position = i;
    }
    const std::vector<byte> payload{
        byte{0xff}, byte{0}, byte{0}, byte{1}, byte{1}, byte{0x20}, byte{0x42},
        byte{0}, byte{0}, byte{1}, byte{2}, byte{0x20}, byte{0x43}};
    const auto setup = [&] {
        Mpeg2Input input;
        CHECK(input.append(VAPictureParameterBufferType, sizeof(picture), serialize(&picture)) == VA_STATUS_SUCCESS);
        CHECK(input.append(VAIQMatrixBufferType, sizeof(matrices), serialize(&matrices)) == VA_STATUS_SUCCESS);
        return input;
    };

    auto input = setup();
    CHECK(input.append(VASliceParameterBufferType, sizeof(slices[0]), serialize(slices.data(), 2)) == VA_STATUS_SUCCESS);
    CHECK(input.append(VASliceDataBufferType, 1, payload) == VA_STATUS_SUCCESS);
    const auto prepared = input.finish(320, 240);
    CHECK((prepared.references == std::array<VASurfaceID, 2>{17, 23}));
    CHECK((prepared.picture.f_code == std::array<unsigned, 4>{1, 2, 3, 4}));
    CHECK(prepared.picture.intra[2] == 13 && prepared.picture.intra[8] == 10);
    CHECK((prepared.stream.offsets == std::vector<std::uint32_t>{0, 6}));
    CHECK(prepared.stream.bytes[0] == byte{0} && prepared.stream.bytes[9] == byte{2});
    rejects([&] { input.finish(320, 256); });

    auto partial = setup();
    slices[1].slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN;
    CHECK(partial.append(VASliceParameterBufferType, sizeof(slices[0]), serialize(slices.data(), 2)) == VA_STATUS_SUCCESS);
    CHECK(partial.append(VASliceDataBufferType, 1, payload) == VA_STATUS_ERROR_INVALID_PARAMETER);
    rejects([&] { partial.finish(320, 240); });

    auto wrong_row = setup();
    slices[1].slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    slices[1].slice_vertical_position = 2;
    CHECK(wrong_row.append(VASliceParameterBufferType, sizeof(slices[0]), serialize(slices.data(), 2)) == VA_STATUS_SUCCESS);
    CHECK(wrong_row.append(VASliceDataBufferType, 1, payload) == VA_STATUS_ERROR_INVALID_PARAMETER);

    auto duplicate = setup();
    CHECK(duplicate.append(VASliceParameterBufferType, sizeof(slices[0]), serialize(slices.data())) ==
          VA_STATUS_SUCCESS);
    CHECK(duplicate.append(VASliceDataBufferType, 1, payload) == VA_STATUS_SUCCESS);
    CHECK(duplicate.append(VASliceParameterBufferType, sizeof(slices[0]), serialize(slices.data())) ==
          VA_STATUS_SUCCESS);
    CHECK(duplicate.append(VASliceDataBufferType, 1, payload) == VA_STATUS_ERROR_INVALID_PARAMETER);

    auto malformed_extension = setup();
    slices[1].slice_vertical_position = 1;
    slices[1].intra_slice_flag = 1;
    slices[1].slice_data_size = 5;
    auto malformed_payload = payload;
    malformed_payload[11] = byte{0x24};
    CHECK(malformed_extension.append(VASliceParameterBufferType, sizeof(slices[0]), serialize(slices.data(), 2)) ==
          VA_STATUS_SUCCESS);
    CHECK(malformed_extension.append(VASliceDataBufferType, 1, malformed_payload) == VA_STATUS_ERROR_INVALID_PARAMETER);

    flags.progressive_frame = flags.frame_pred_frame_dct = 0;
    auto interlaced = setup();
    slices[0].slice_vertical_position = 15;
    auto padded_row = payload;
    padded_row[4] = byte{16};
    CHECK(interlaced.append(VASliceParameterBufferType, sizeof(slices[0]), serialize(slices.data())) ==
          VA_STATUS_SUCCESS);
    CHECK(interlaced.append(VASliceDataBufferType, 1, padded_row) == VA_STATUS_SUCCESS);
    const auto frame = interlaced.finish(320, 240);
    const auto config = tegra::mpeg2_picture_setup(frame.picture, frame.stream, 320);
    CHECK(config[0x58] == byte{3} && config[0x5b] == byte{0});
    CHECK(config[0x74] == byte{0} && config[0x8c] == byte{0});

    flags.picture_structure = 1;
    flags.is_first_field = 1;
    auto first_field = setup();
    slices[0].slice_vertical_position = 7;
    auto final_slice = payload;
    final_slice[4] = byte{8};
    final_slice.insert(final_slice.begin() + 7, {byte{0}, byte{0}, byte{1}, byte{0xb7}});
    slices[0].slice_data_size = 10;
    CHECK(first_field.append(VASliceParameterBufferType, sizeof(slices[0]), serialize(slices.data())) ==
          VA_STATUS_SUCCESS);
    CHECK(first_field.append(VASliceDataBufferType, 1, final_slice) == VA_STATUS_SUCCESS);
    const auto field = first_field.finish(320, 240);
    CHECK(field.picture.structure == tegra::Mpeg2Structure::top && field.first_field);
    CHECK(field.stream.bytes.size() == 6 + tegra::mpeg2_eos_bytes);

    auto unsupported = Mpeg2Input{};
    flags.frame_pred_frame_dct = 1;
    CHECK(unsupported.append(VAPictureParameterBufferType, sizeof(picture), serialize(&picture)) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    auto missing = Mpeg2Input{};
    flags.picture_structure = 3;
    picture.backward_reference_picture = VA_INVALID_SURFACE;
    CHECK(missing.append(VAPictureParameterBufferType, sizeof(picture), serialize(&picture)) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
}
