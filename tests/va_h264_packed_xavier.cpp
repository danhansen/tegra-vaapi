#include "h264_packed.hpp"

#include <fcntl.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_h264.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace {
void check(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

void require_status(VAStatus status)
{
    if (status != VA_STATUS_SUCCESS)
        throw std::runtime_error(vaErrorStr(status));
}

constexpr unsigned width = 320, height = 240;

void exercise(VADisplay va, unsigned mode, const tegra::H264PackedHeaders &sets)
{
    VAConfigAttrib attributes[] = {{VAConfigAttribRateControl, VA_RC_CQP},
                                   {VAConfigAttribEncPackedHeaders, mode}};
    VAConfigID config;
    require_status(vaCreateConfig(va, VAProfileH264Main, VAEntrypointEncSlice, attributes, 2, &config));
    std::array<VAConfigAttrib, 16> reported;
    VAProfile profile;
    VAEntrypoint entrypoint;
    int count;
    check(vaMaxNumConfigAttributes(va) <= int(reported.size()), "config attribute capacity");
    require_status(vaQueryConfigAttributes(va, config, &profile, &entrypoint, reported.data(), &count));
    const auto selected = std::find_if(reported.begin(), reported.begin() + count,
        [](const auto &attr) { return attr.type == VAConfigAttribEncPackedHeaders; });
    check(selected != reported.begin() + count && selected->value == mode, "wrong packed header subset");

    VASurfaceID surfaces[3];
    require_status(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, width, height, surfaces, 3, nullptr, 0));
    VAContextID context;
    require_status(vaCreateContext(va, config, width, height, VA_PROGRESSIVE, surfaces, 3, &context));
    require_status(vaDestroyConfig(va, config));
    VAImageFormat format{};
    format.fourcc = VA_FOURCC_NV12;
    VAImage image;
    require_status(vaCreateImage(va, &format, width, height, &image));
    void *mapped;
    require_status(vaMapBuffer(va, image.buf, &mapped));
    std::memset(mapped, 96, image.offsets[1]);
    std::memset(static_cast<unsigned char *>(mapped) + image.offsets[1], 128, image.data_size - image.offsets[1]);
    require_status(vaUnmapBuffer(va, image.buf));
    require_status(vaPutImage(va, surfaces[0], image.image_id, 0, 0, width, height, 0, 0, width, height));
    require_status(vaDestroyImage(va, image.image_id));

    VABufferID coded;
    require_status(vaCreateBuffer(va, context, VAEncCodedBufferType, 65536, 1, nullptr, &coded));
    VAEncSequenceParameterBufferH264 sequence{};
    sequence.level_idc = 21;
    sequence.intra_period = sequence.intra_idr_period = 2;
    sequence.ip_period = 1;
    sequence.max_num_ref_frames = 1;
    sequence.picture_width_in_mbs = width / 16;
    sequence.picture_height_in_mbs = height / 16;
    sequence.seq_fields.bits.chroma_format_idc = 1;
    sequence.seq_fields.bits.frame_mbs_only_flag = 1;
    sequence.seq_fields.bits.log2_max_frame_num_minus4 = 4;
    sequence.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 4;
    VAEncPictureParameterBufferH264 picture{};
    picture.CurrPic.picture_id = surfaces[1];
    picture.coded_buf = coded;
    picture.pic_init_qp = 26;
    picture.pic_fields.bits.idr_pic_flag = 1;
    picture.pic_fields.bits.reference_pic_flag = 1;
    picture.pic_fields.bits.entropy_coding_mode_flag = 1;
    picture.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    for (auto &ref : picture.ReferenceFrames)
        ref.picture_id = VA_INVALID_SURFACE;
    VAEncSliceParameterBufferH264 slice{};
    slice.slice_type = 2;
    slice.slice_qp_delta = -1;
    slice.num_macroblocks = width / 16 * (height / 16);
    slice.macroblock_info = VA_INVALID_ID;
    for (auto &ref : slice.RefPicList0)
        ref.picture_id = VA_INVALID_SURFACE;
    for (auto &ref : slice.RefPicList1)
        ref.picture_id = VA_INVALID_SURFACE;
    VABufferID buffers[5];
    require_status(vaCreateBuffer(va, context, VAEncSequenceParameterBufferType, sizeof(sequence), 1, &sequence, buffers));
    require_status(vaCreateBuffer(va, context, VAEncPictureParameterBufferType, sizeof(picture), 1, &picture, buffers + 1));
    require_status(vaCreateBuffer(va, context, VAEncSliceParameterBufferType, sizeof(slice), 1, &slice, buffers + 2));

    auto expected = sets;
    auto &nal = mode == VA_ENC_PACKED_HEADER_SEQUENCE ? expected.sps : expected.pps;
    // Use a legal, distinct nal_ref_idc so silently generating the supplied
    // parameter set would fail the comparison below.
    nal[4] = (nal[4] & std::byte{0x1f}) | std::byte{0x40};
    VAEncPackedHeaderParameterBuffer header{};
    header.type = mode == VA_ENC_PACKED_HEADER_SEQUENCE ? VAEncPackedHeaderSequence : VAEncPackedHeaderPicture;
    header.bit_length = nal.size() * 8;
    header.has_emulation_bytes = 1;
    require_status(vaCreateBuffer(va, context, VAEncPackedHeaderParameterBufferType, sizeof(header), 1, &header, buffers + 3));
    require_status(vaCreateBuffer(va, context, VAEncPackedHeaderDataBufferType, nal.size(), 1, nal.data(), buffers + 4));
    require_status(vaBeginPicture(va, context, surfaces[0]));
    require_status(vaRenderPicture(va, context, buffers, 5));
    require_status(vaEndPicture(va, context));
    for (const auto id : buffers)
        require_status(vaDestroyBuffer(va, id));
    require_status(vaSyncBuffer(va, coded, VA_TIMEOUT_INFINITE));
    require_status(vaMapBuffer(va, coded, &mapped));
    const auto *segment = static_cast<const VACodedBufferSegment *>(mapped);
    const auto *bytes = static_cast<const std::byte *>(segment->buf);
    check(segment->size > sets.sps.size() + sets.pps.size() && !segment->next,
          "missing coded picture or complementary parameter set");
    check(std::equal(expected.sps.begin(), expected.sps.end(), bytes) &&
          std::equal(expected.pps.begin(), expected.pps.end(), bytes + expected.sps.size()), "unexpected emitted SPS/PPS");
    require_status(vaUnmapBuffer(va, coded));

    if (mode == VA_ENC_PACKED_HEADER_PICTURE) {
        picture.ReferenceFrames[0] = picture.CurrPic;
        picture.CurrPic.picture_id = surfaces[2];
        picture.CurrPic.frame_idx = 1;
        picture.CurrPic.TopFieldOrderCnt = picture.CurrPic.BottomFieldOrderCnt = 2;
        picture.frame_num = 1;
        picture.pic_fields.bits.idr_pic_flag = 0;
        slice.slice_type = 0;
        slice.pic_order_cnt_lsb = 2;
        slice.RefPicList0[0] = picture.ReferenceFrames[0];
        const auto submit_p = [&](std::vector<std::byte> supplied) {
            require_status(vaCreateBuffer(va, context, VAEncPictureParameterBufferType, sizeof(picture), 1, &picture, buffers));
            require_status(vaCreateBuffer(va, context, VAEncSliceParameterBufferType, sizeof(slice), 1, &slice, buffers + 1));
            require_status(vaCreateBuffer(va, context, VAEncPackedHeaderParameterBufferType, sizeof(header), 1, &header, buffers + 2));
            require_status(vaCreateBuffer(va, context, VAEncPackedHeaderDataBufferType,
                                          supplied.size(), 1, supplied.data(), buffers + 3));
            require_status(vaBeginPicture(va, context, surfaces[0]));
            require_status(vaRenderPicture(va, context, buffers, 4));
            const auto status = vaEndPicture(va, context);
            for (unsigned i = 0; i < 4; ++i)
                require_status(vaDestroyBuffer(va, buffers[i]));
            return status;
        };
        check(submit_p(sets.pps) == VA_STATUS_ERROR_INVALID_PARAMETER,
              "changed packed PPS was accepted inside a GOP");
        require_status(submit_p(nal));
        require_status(vaSyncBuffer(va, coded, VA_TIMEOUT_INFINITE));
        require_status(vaMapBuffer(va, coded, &mapped));
        const auto *p_segment = static_cast<const VACodedBufferSegment *>(mapped);
        check(p_segment->size > expected.pps.size() &&
              std::equal(expected.pps.begin(), expected.pps.end(), static_cast<const std::byte *>(p_segment->buf)),
              "an explicitly supplied PPS was not emitted before the P slice");
        require_status(vaUnmapBuffer(va, coded));
    }
    require_status(vaDestroyContext(va, context));
    require_status(vaDestroyBuffer(va, coded));
    require_status(vaDestroySurfaces(va, surfaces, 3));
}
}

int main(int argc, char **argv)
{
    try {
        check(argc == 2, "expected a DRM render node");
        const int fd = open(argv[1], O_RDWR | O_CLOEXEC);
        check(fd >= 0, "could not open DRM render node");
        VADisplay va = vaGetDisplayDRM(fd);
        check(va, "could not create VA display");
        int major, minor;
        require_status(vaInitialize(va, &major, &minor));
        const tegra::H264Headers syntax{width, height, 21, 8, 8, 1, 1};
        const auto sets = tegra::split_h264_packed_headers(tegra::h264_headers(syntax), true);
        exercise(va, VA_ENC_PACKED_HEADER_SEQUENCE, sets);
        exercise(va, VA_ENC_PACKED_HEADER_PICTURE, sets);
        require_status(vaTerminate(va));
        close(fd);
        std::puts("SPS-only and PPS-only VA configurations emit correct sets, including PPS on a P picture");
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
