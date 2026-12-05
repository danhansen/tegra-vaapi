// Exercise the public VA encoder object lifetimes on Tegra194.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_h264.h>

#define CHECK(x) do {     if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define VA(x) do {     VAStatus status = (x);     if (status != VA_STATUS_SUCCESS) {         fprintf(stderr, "%s: %s\n", #x, vaErrorStr(status)); exit(1);     } } while (0)

enum { width = 320, height = 240, luma = width * height, frame_size = luma * 3 / 2 };

static void submit(VADisplay display, VAContextID context, VASurfaceID input,
                   VASurfaceID reconstruction, VABufferID coded)
{
    VAEncSequenceParameterBufferH264 sequence = {
        .level_idc = 21, .intra_period = 1, .intra_idr_period = 1, .ip_period = 1,
        .max_num_ref_frames = 1, .picture_width_in_mbs = 20, .picture_height_in_mbs = 15,
    };
    sequence.seq_fields.bits.chroma_format_idc = 1;
    sequence.seq_fields.bits.frame_mbs_only_flag = 1;
    sequence.seq_fields.bits.direct_8x8_inference_flag = 1;
    sequence.seq_fields.bits.log2_max_frame_num_minus4 = 4;
    sequence.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 4;

    VAEncPictureParameterBufferH264 picture = {
        .CurrPic.picture_id = reconstruction, .coded_buf = coded, .pic_init_qp = 26,
    };
    picture.pic_fields.bits.idr_pic_flag = 1;
    picture.pic_fields.bits.reference_pic_flag = 1;
    picture.pic_fields.bits.entropy_coding_mode_flag = 1;
    picture.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    for (unsigned i = 0; i < 16; ++i)
        picture.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;

    VAEncSliceParameterBufferH264 slice = {
        .num_macroblocks = 300, .macroblock_info = VA_INVALID_ID,
        .slice_type = 2, .slice_qp_delta = -1,
    };
    for (unsigned i = 0; i < 32; ++i) {
        slice.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
        slice.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
    }

    VABufferID params[3];
    VA(vaCreateBuffer(display, context, VAEncSequenceParameterBufferType,
                      sizeof(sequence), 1, &sequence, &params[0]));
    VA(vaCreateBuffer(display, context, VAEncPictureParameterBufferType,
                      sizeof(picture), 1, &picture, &params[1]));
    VA(vaCreateBuffer(display, context, VAEncSliceParameterBufferType,
                      sizeof(slice), 1, &slice, &params[2]));
    VA(vaBeginPicture(display, context, input));
    VA(vaRenderPicture(display, context, params, 3));
    VA(vaEndPicture(display, context));
    for (unsigned i = 0; i < 3; ++i)
        VA(vaDestroyBuffer(display, params[i]));
}

int main(int argc, char **argv)
{
    const char *node = argc > 1 ? argv[1] : "/dev/dri/renderD128";
    int fd = open(node, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    VADisplay display = vaGetDisplayDRM(fd);
    CHECK(display);
    int major, minor;
    VA(vaInitialize(display, &major, &minor));
    VAConfigAttrib cqp = {.type = VAConfigAttribRateControl, .value = VA_RC_CQP};
    VAConfigID config;
    VA(vaCreateConfig(display, VAProfileH264Main, VAEntrypointEncSlice, &cqp, 1, &config));
    VAConfigAttrib reported[16];
    VAProfile profile;
    VAEntrypoint entrypoint;
    int attributes;
    CHECK(vaMaxNumConfigAttributes(display) <= 16);
    VA(vaQueryConfigAttributes(display, config, &profile, &entrypoint, reported, &attributes));
    CHECK(profile == VAProfileH264Main && entrypoint == VAEntrypointEncSlice && attributes == 5);
    VAConfigAttrib unsupported = {.type = VAConfigAttribEncQualityRange, .value = VA_ATTRIB_NOT_SUPPORTED};
    VAConfigID rejected;
    CHECK(vaCreateConfig(display, VAProfileH264Main, VAEntrypointEncSlice,
                         &unsupported, 1, &rejected) == VA_STATUS_ERROR_ATTR_NOT_SUPPORTED);
    VASurfaceID surfaces[4];
    VA(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, width, height, surfaces, 4, NULL, 0));
    VAContextID context;
    VA(vaCreateContext(display, config, width, height, VA_PROGRESSIVE, surfaces, 4, &context));
    VA(vaDestroyConfig(display, config));

    VAImage image;
    VAImageFormat format = {.fourcc = VA_FOURCC_NV12};
    VA(vaCreateImage(display, &format, width, height, &image));
    unsigned char expected[frame_size];
    memset(expected, 96, luma);
    for (unsigned i = luma; i < frame_size; i += 2) {
        expected[i] = 88;
        expected[i + 1] = 160;
    }
    void *mapped = NULL;
    VA(vaMapBuffer(display, image.buf, &mapped));
    CHECK(image.data_size == sizeof(expected));
    memcpy(mapped, expected, sizeof(expected));
    VA(vaUnmapBuffer(display, image.buf));
    VA(vaPutImage(display, surfaces[0], image.image_id, 0, 0, width, height, 0, 0, width, height));

    VABufferID coded[3];
    for (unsigned i = 0; i < 3; ++i)
        VA(vaCreateBuffer(display, context, VAEncCodedBufferType, i == 1 ? 4 : 4096, 1, NULL, &coded[i]));
    for (unsigned i = 0; i < 3; ++i)
        submit(display, context, surfaces[0], surfaces[i + 1], coded[i]);
    VA(vaDestroyContext(display, context));
    VAStatus poll = vaSyncBuffer(display, coded[0], 0);
    CHECK(poll == VA_STATUS_SUCCESS || poll == VA_STATUS_ERROR_TIMEDOUT);
    VA(vaSyncBuffer(display, coded[0], VA_TIMEOUT_INFINITE));
    CHECK(vaSyncBuffer(display, coded[1], VA_TIMEOUT_INFINITE) == VA_STATUS_ERROR_NOT_ENOUGH_BUFFER);
    CHECK(vaMapBuffer(display, coded[1], &mapped) == VA_STATUS_ERROR_NOT_ENOUGH_BUFFER);
    VA(vaSyncBuffer(display, coded[2], VA_TIMEOUT_INFINITE));
    VA(vaSyncSurface(display, surfaces[0]));

    for (unsigned i = 0; i < 3; i += 2) {
        unsigned char packet[4096];
        VA(vaMapBuffer(display, coded[i], &mapped));
        const VACodedBufferSegment *segment = mapped;
        const size_t size = segment->size;
        CHECK(size > 20 && size <= sizeof(packet) && !segment->next);
        memcpy(packet, segment->buf, size);
        VA(vaUnmapBuffer(display, coded[i]));
        VA(vaMapBuffer(display, coded[i], &mapped));
        segment = mapped;
        CHECK(segment->size == size && memcmp(segment->buf, packet, size) == 0);
        VA(vaUnmapBuffer(display, coded[i]));
    }
    for (unsigned i = 0; i < 4; ++i) {
        VA(vaMapBuffer(display, image.buf, &mapped));
        memset(mapped, 0xff, image.data_size);
        VA(vaUnmapBuffer(display, image.buf));
        VA(vaGetImage(display, surfaces[i], 0, 0, width, height, image.image_id));
        VA(vaMapBuffer(display, image.buf, &mapped));
        CHECK(memcmp(mapped, expected, sizeof(expected)) == 0);
        VA(vaUnmapBuffer(display, image.buf));
    }
    for (unsigned i = 0; i < 3; ++i)
        VA(vaDestroyBuffer(display, coded[i]));
    VA(vaDestroyImage(display, image.image_id));
    VA(vaDestroySurfaces(display, surfaces, 4));
    VA(vaTerminate(display));
    close(fd);
    puts("VA NVENC verified stable repeated maps, overflow, early context retirement and exact reconstruction");
    return 0;
}
