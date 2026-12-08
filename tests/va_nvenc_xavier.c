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

struct geometry {
    unsigned width, height, coded_width, coded_height, level, rate;
};

struct rate_update {
    unsigned bitrate, buffer, fullness, reset;
};

static VAStatus submit(VADisplay display, VAContextID context, VASurfaceID input,
                       VASurfaceID reconstruction, VABufferID coded, struct geometry g,
                       const struct rate_update *update)
{
    VAEncSequenceParameterBufferH264 sequence = {
        .level_idc = g.level, .intra_period = 1, .intra_idr_period = 1, .ip_period = 1,
        .max_num_ref_frames = 1, .picture_width_in_mbs = g.coded_width / 16,
        .picture_height_in_mbs = g.coded_height / 16,
        .frame_crop_right_offset = (g.coded_width - g.width) / 2,
        .frame_crop_bottom_offset = (g.coded_height - g.height) / 2,
        .frame_cropping_flag = g.coded_width != g.width || g.coded_height != g.height,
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
        .num_macroblocks = (g.coded_width / 16) * (g.coded_height / 16), .macroblock_info = VA_INVALID_ID,
        .slice_type = 2, .slice_qp_delta = -1,
    };
    for (unsigned i = 0; i < 32; ++i) {
        slice.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
        slice.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
    }

    VABufferID params[6];
    VA(vaCreateBuffer(display, context, VAEncSequenceParameterBufferType,
                      sizeof(sequence), 1, &sequence, &params[0]));
    VA(vaCreateBuffer(display, context, VAEncPictureParameterBufferType,
                      sizeof(picture), 1, &picture, &params[1]));
    VA(vaCreateBuffer(display, context, VAEncSliceParameterBufferType,
                      sizeof(slice), 1, &slice, &params[2]));
    unsigned count = 3;
    if (g.rate) {
        struct {
            VAEncMiscParameterType type;
            VAEncMiscParameterFrameRate rate;
        } misc = {VAEncMiscParameterTypeFrameRate, {.framerate = g.rate}};
        VA(vaCreateBuffer(display, context, VAEncMiscParameterBufferType,
                          sizeof(misc), 1, &misc, &params[count++]));
    }
    if (update) {
        struct {
            VAEncMiscParameterType type;
            VAEncMiscParameterRateControl settings;
        } rate = {VAEncMiscParameterTypeRateControl, {
            .bits_per_second = update->bitrate, .target_percentage = 100,
            .rc_flags.bits.reset = update->reset,
        }};
        struct {
            VAEncMiscParameterType type;
            VAEncMiscParameterHRD parameters;
        } hrd = {VAEncMiscParameterTypeHRD, {
            .initial_buffer_fullness = update->fullness, .buffer_size = update->buffer,
        }};
        VA(vaCreateBuffer(display, context, VAEncMiscParameterBufferType,
                          sizeof(rate), 1, &rate, &params[count++]));
        VA(vaCreateBuffer(display, context, VAEncMiscParameterBufferType,
                          sizeof(hrd), 1, &hrd, &params[count++]));
    }
    VA(vaBeginPicture(display, context, input));
    VA(vaRenderPicture(display, context, params, count));
    VAStatus result = vaEndPicture(display, context);
    for (unsigned i = 0; i < count; ++i)
        VA(vaDestroyBuffer(display, params[i]));
    return result;
}

static void write_file(const char *path, const void *bytes, size_t count)
{
    FILE *out = fopen(path, "wb");
    CHECK(out);
    CHECK(fwrite(bytes, 1, count, out) == count);
    CHECK(fclose(out) == 0);
}

static void cropped(VADisplay display, VAConfigID config, struct geometry g,
                    const char *bitstream_path, const char *reconstruction_path)
{
    VASurfaceID source, reconstruction;
    VA(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, g.width, g.height, &source, 1, NULL, 0));
    VA(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, g.coded_width, g.coded_height,
                        &reconstruction, 1, NULL, 0));
    VAContextID context;
    VA(vaCreateContext(display, config, g.coded_width, g.coded_height, VA_PROGRESSIVE,
                       &reconstruction, 1, &context));

    VAImageFormat format = {.fourcc = VA_FOURCC_NV12};
    VAImage image;
    VA(vaCreateImage(display, &format, g.width, g.height, &image));
    void *mapped;
    VA(vaMapBuffer(display, image.buf, &mapped));
    unsigned char *data = mapped;
    for (unsigned y = 0; y < g.height; ++y)
        for (unsigned x = 0; x < g.width; ++x)
            data[image.offsets[0] + y * image.pitches[0] + x] =
                (x >= g.width - 8 || y >= g.height - 8) ? 208 : 40 + 14 * ((x / 32 + y / 16) % 9);
    for (unsigned y = 0; y < g.height / 2; ++y)
        for (unsigned x = 0; x < g.width; x += 2) {
            const unsigned offset = image.offsets[1] + y * image.pitches[1] + x;
            data[offset] = 72 + 8 * ((x / 32 + y / 8) % 8);
            data[offset + 1] = 192 - 9 * ((x / 32 + y / 8) % 8);
        }
    VA(vaUnmapBuffer(display, image.buf));
    VA(vaPutImage(display, source, image.image_id, 0, 0, g.width, g.height,
                  0, 0, g.width, g.height));
    VA(vaDestroyImage(display, image.image_id));

    VABufferID coded;
    VA(vaCreateBuffer(display, context, VAEncCodedBufferType,
                      3 * g.coded_width * g.coded_height + 65536, 1, NULL, &coded));
    struct geometry invalid_rate = g;
    invalid_rate.rate = 120;
    CHECK(submit(display, context, source, reconstruction, coded, invalid_rate, NULL) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(vaSyncBuffer(display, coded, 0) == VA_STATUS_ERROR_INVALID_BUFFER);
    VA(submit(display, context, source, reconstruction, coded, g, NULL));
    VA(vaDestroyContext(display, context));
    VA(vaSyncBuffer(display, coded, VA_TIMEOUT_INFINITE));
    VA(vaMapBuffer(display, coded, &mapped));
    const VACodedBufferSegment *segment = mapped;
    CHECK(segment->size && !segment->next);
    write_file(bitstream_path, segment->buf, segment->size);
    VA(vaUnmapBuffer(display, coded));
    VA(vaDestroyBuffer(display, coded));

    VA(vaCreateImage(display, &format, g.coded_width, g.coded_height, &image));
    VA(vaMapBuffer(display, image.buf, &mapped));
    memset(mapped, 0xff, image.data_size);
    VA(vaUnmapBuffer(display, image.buf));
    VA(vaGetImage(display, reconstruction, 0, 0, g.coded_width, g.coded_height, image.image_id));
    VA(vaMapBuffer(display, image.buf, &mapped));
    CHECK(image.offsets[0] == 0 && image.offsets[1] == g.coded_width * g.coded_height);
    CHECK(image.pitches[0] == g.coded_width && image.pitches[1] == g.coded_width);
    write_file(reconstruction_path, mapped, g.coded_width * g.coded_height * 3 / 2);
    VA(vaUnmapBuffer(display, image.buf));
    VA(vaDestroyImage(display, image.image_id));
    VASurfaceID surfaces[] = {source, reconstruction};
    VA(vaDestroySurfaces(display, surfaces, 2));
}

int main(int argc, char **argv)
{
    const int rate_reset = argc == 3 && !strcmp(argv[2], "--rate-reset");
    CHECK(argc <= 2 || argc == 5 || rate_reset);
    const char *node = argc > 1 ? argv[1] : "/dev/dri/renderD128";
    int fd = open(node, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    VADisplay display = vaGetDisplayDRM(fd);
    CHECK(display);
    int major, minor;
    VA(vaInitialize(display, &major, &minor));
    VAConfigAttrib rate = {.type = VAConfigAttribRateControl, .value = rate_reset ? VA_RC_CBR : VA_RC_CQP};
    VAConfigID config;
    VA(vaCreateConfig(display, VAProfileH264Main, VAEntrypointEncSlice, &rate, 1, &config));
    VAConfigAttrib reported[16];
    VAProfile profile;
    VAEntrypoint entrypoint;
    int attributes;
    CHECK(vaMaxNumConfigAttributes(display) <= 16);
    VA(vaQueryConfigAttributes(display, config, &profile, &entrypoint, reported, &attributes));
    CHECK(profile == VAProfileH264Main && entrypoint == VAEntrypointEncSlice && attributes == 6);
    int reports_encode_rate = 0;
    for (int i = 0; i < attributes; ++i)
        if (reported[i].type == VAConfigAttribProcessingRate)
            reports_encode_rate = reported[i].value == VA_PROCESSING_RATE_ENCODE;
    CHECK(reports_encode_rate);
    VAConfigAttrib unsupported = {.type = VAConfigAttribEncQualityRange, .value = VA_ATTRIB_NOT_SUPPORTED};
    VAConfigID rejected;
    CHECK(vaCreateConfig(display, VAProfileH264Main, VAEntrypointEncSlice,
                         &unsupported, 1, &rejected) == VA_STATUS_ERROR_ATTR_NOT_SUPPORTED);
    if (argc == 5) {
        CHECK(strcmp(argv[2], "854x480") == 0 || strcmp(argv[2], "1920x1080") == 0);
        const struct geometry g = strcmp(argv[2], "854x480") == 0
            ? (struct geometry){854, 480, 864, 480, 30, 24}
            : (struct geometry){1920, 1080, 1920, 1088, 40, 24};
        cropped(display, config, g, argv[3], argv[4]);
        VA(vaDestroyConfig(display, config));
        VA(vaTerminate(display));
        close(fd);
        return 0;
    }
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

    if (rate_reset) {
        const struct rate_update cases[] = {
            {250000, 500000, 100000, 0},
            {250000, 500000, 100000, 0},
            {350000, 700000, 175000, 0},
            {350000, 700000, 175000, 1},
        };
        VABufferID coded[sizeof(cases) / sizeof(cases[0])];
        const struct geometry g = {width, height, width, height, 21, 24};
        for (unsigned i = 0; i < sizeof(coded) / sizeof(coded[0]); ++i) {
            VA(vaCreateBuffer(display, context, VAEncCodedBufferType, 3 * luma + 65536, 1, NULL, &coded[i]));
            VA(submit(display, context, surfaces[0], surfaces[1 + i % 3], coded[i], g, &cases[i]));
        }
        for (unsigned i = 0; i < sizeof(coded) / sizeof(coded[0]); ++i) {
            VA(vaSyncBuffer(display, coded[i], VA_TIMEOUT_INFINITE));
            VA(vaMapBuffer(display, coded[i], &mapped));
            const VACodedBufferSegment *segment = mapped;
            CHECK(segment->size && !segment->next);
            VA(vaUnmapBuffer(display, coded[i]));
            VA(vaDestroyBuffer(display, coded[i]));
        }
        VA(vaDestroyContext(display, context));
        VA(vaDestroyImage(display, image.image_id));
        VA(vaDestroySurfaces(display, surfaces, 4));
        VA(vaTerminate(display));
        close(fd);
        return 0;
    }

    VABufferID coded[3];
    for (unsigned i = 0; i < 3; ++i)
        VA(vaCreateBuffer(display, context, VAEncCodedBufferType, i == 1 ? 4 : 4096, 1, NULL, &coded[i]));
    VASurfaceID wrong_format;
    VA(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420_10, width, height, &wrong_format, 1, NULL, 0));
    CHECK(submit(display, context, surfaces[0], wrong_format, coded[0],
                 (struct geometry){width, height, width, height, 21, 0}, NULL) == VA_STATUS_ERROR_INVALID_SURFACE);
    VA(vaDestroySurfaces(display, &wrong_format, 1));
    for (unsigned i = 0; i < 3; ++i)
        VA(submit(display, context, surfaces[0], surfaces[i + 1], coded[i],
                  (struct geometry){width, height, width, height, 21, 0}, NULL));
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
        // The second packet overflowed. Its reconstruction carries the same
        // failure, while the subsequent IDR and the source are readable.
        if (i == 2) {
            CHECK(vaGetImage(display, surfaces[i], 0, 0, width, height, image.image_id) ==
                  VA_STATUS_ERROR_NOT_ENOUGH_BUFFER);
            continue;
        }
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
