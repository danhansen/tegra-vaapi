// Exercise lossless AVC I/P encode and reconstruction via the public VA API.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_h264.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define VA(x) do { VAStatus s_ = (x); if (s_ != VA_STATUS_SUCCESS) { \
    fprintf(stderr, "%s: %s\n", #x, vaErrorStr(s_)); exit(1); } } while (0)

enum { max_frames = 8 };
static const VAProfile high444_predictive = (VAProfile)41;

struct geometry {
    unsigned width, height, coded_width, coded_height, level;
};

static VAPictureH264 reference(VASurfaceID id, unsigned frame)
{
    return (VAPictureH264){
        .picture_id = id, .frame_idx = frame,
        .TopFieldOrderCnt = 2 * frame, .BottomFieldOrderCnt = 2 * frame,
        .flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE,
    };
}

static VAStatus submit(VADisplay va, VAContextID context, VASurfaceID source, VASurfaceID recon,
                       VASurfaceID previous, VABufferID coded, struct geometry g, unsigned frame, int qp)
{
    VAEncSequenceParameterBufferH264 sequence = {
        .level_idc = g.level, .intra_period = max_frames, .intra_idr_period = max_frames, .ip_period = 1,
        .max_num_ref_frames = 1, .picture_width_in_mbs = g.coded_width / 16,
        .picture_height_in_mbs = g.coded_height / 16, .frame_cropping_flag = 1,
        .frame_crop_right_offset = g.coded_width - g.width,
        .frame_crop_bottom_offset = g.coded_height - g.height,
    };
    sequence.seq_fields.bits.chroma_format_idc = 3;
    sequence.seq_fields.bits.frame_mbs_only_flag = 1;
    sequence.seq_fields.bits.direct_8x8_inference_flag = 1;
    sequence.seq_fields.bits.log2_max_frame_num_minus4 = 4;
    sequence.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 4;

    VAEncPictureParameterBufferH264 picture = {
        .CurrPic = reference(recon, frame), .coded_buf = coded, .pic_init_qp = 26, .frame_num = frame,
    };
    picture.pic_fields.bits.idr_pic_flag = !frame;
    picture.pic_fields.bits.reference_pic_flag = 1;
    picture.pic_fields.bits.transform_8x8_mode_flag = 1;
    picture.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    for (unsigned i = 0; i < 16; ++i)
        picture.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;

    VAEncSliceParameterBufferH264 slice = {
        .num_macroblocks = (g.coded_width / 16) * (g.coded_height / 16), .macroblock_info = VA_INVALID_ID,
        .slice_type = frame ? 0 : 2, .slice_qp_delta = qp - 26, .pic_order_cnt_lsb = 2 * frame,
    };
    for (unsigned i = 0; i < 32; ++i) {
        slice.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
        slice.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
    }
    if (frame) {
        picture.ReferenceFrames[0] = reference(previous, frame - 1);
        slice.RefPicList0[0] = picture.ReferenceFrames[0];
    }

    VABufferID buffers[3];
    VA(vaCreateBuffer(va, context, VAEncSequenceParameterBufferType, sizeof(sequence), 1, &sequence, buffers));
    VA(vaCreateBuffer(va, context, VAEncPictureParameterBufferType, sizeof(picture), 1, &picture, buffers + 1));
    VA(vaCreateBuffer(va, context, VAEncSliceParameterBufferType, sizeof(slice), 1, &slice, buffers + 2));
    VA(vaBeginPicture(va, context, source));
    VA(vaRenderPicture(va, context, buffers, 3));
    const VAStatus status = vaEndPicture(va, context);
    for (unsigned i = 0; i < 3; ++i)
        VA(vaDestroyBuffer(va, buffers[i]));
    return status;
}

static void copy_pixels(const VAImage *image, struct geometry g, unsigned char *va,
                        unsigned char *nv24, int upload)
{
    CHECK(image->num_planes == 3);
    for (unsigned y = 0; y < g.height; ++y)
        for (unsigned x = 0; x < g.width; ++x) {
            const unsigned sample = y * g.width + x;
            unsigned char *luma = va + image->offsets[0] + y * image->pitches[0] + x;
            unsigned char *u = va + image->offsets[1] + y * image->pitches[1] + x;
            unsigned char *v = va + image->offsets[2] + y * image->pitches[2] + x;
            unsigned char *uv = nv24 + g.width * g.height + 2 * sample;
            if (upload) {
                *luma = nv24[sample];
                *u = uv[0];
                *v = uv[1];
            } else {
                nv24[sample] = *luma;
                uv[0] = *u;
                uv[1] = *v;
            }
        }
}

int main(int argc, char **argv)
{
    CHECK(argc == 7 || argc == 8);
    const unsigned frames = argc == 8 ? atoi(argv[7]) : max_frames;
    CHECK(frames >= 2 && frames <= max_frames);
    const unsigned width = atoi(argv[2]), height = atoi(argv[3]);
    const int uhd = (width == 3840 && height == 2160) ||
                    (width == 3838 && height == 2158);
    CHECK(uhd || (width == 320 && height == 240) || (width == 854 && height == 480));
    const struct geometry g = {width, height, (width + 15) & ~15U, (height + 15) & ~15U, uhd ? 51 : 40};
    FILE *input = fopen(argv[4], "rb"), *coded_out = fopen(argv[5], "wb"), *raw = fopen(argv[6], "wb");
    const size_t bytes = 3 * width * height;
    unsigned char *pixels = malloc(bytes);
    CHECK(input && coded_out && raw && pixels);
    const int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    VADisplay va = vaGetDisplayDRM(fd);
    int major, minor;
    VA(vaInitialize(va, &major, &minor));
    VAEntrypoint entries[8];
    int count;
    VA(vaQueryConfigEntrypoints(va, high444_predictive, entries, &count));
    CHECK(count == 1 && entries[0] == VAEntrypointEncSlice);
    VAConfigAttrib attrs[2] = {{VAConfigAttribRateControl, VA_RC_CQP}, {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV444}};
    VAConfigID cfg;
    VA(vaCreateConfig(va, high444_predictive, VAEntrypointEncSlice, attrs, 2, &cfg));

    VASurfaceID source, recon[max_frames];
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV444, width, height, &source, 1, NULL, 0));
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV444, g.coded_width, g.coded_height, recon, frames, NULL, 0));
    VAContextID ctx;
    VA(vaCreateContext(va, cfg, g.coded_width, g.coded_height, VA_PROGRESSIVE, recon, frames, &ctx));
    VA(vaDestroyConfig(va, cfg));

    VAImageFormat format = {.fourcc = VA_FOURCC_444P};
    VAImage in, out;
    VA(vaCreateImage(va, &format, width, height, &in));
    VA(vaCreateImage(va, &format, g.coded_width, g.coded_height, &out));
    VABufferID coded[max_frames];
    for (unsigned frame = 0; frame < frames; ++frame) {
        VA(vaCreateBuffer(va, ctx, VAEncCodedBufferType, 3 * g.coded_width * g.coded_height + 65536,
                          1, NULL, &coded[frame]));
        CHECK(fread(pixels, 1, bytes, input) == bytes);
        void *image;
        VA(vaMapBuffer(va, in.buf, &image));
        copy_pixels(&in, g, image, pixels, 1);
        VA(vaUnmapBuffer(va, in.buf));
        VA(vaPutImage(va, source, in.image_id, 0, 0, width, height, 0, 0, width, height));
        if (!frame)
            CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], g, 0, 1) ==
                  VA_STATUS_ERROR_INVALID_PARAMETER);
        VA(submit(va, ctx, source, recon[frame], frame ? recon[frame - 1] : VA_INVALID_SURFACE,
                  coded[frame], g, frame, 0));
    }
    CHECK(fgetc(input) == EOF && fclose(input) == 0);
    VA(vaDestroyContext(va, ctx));

    for (unsigned frame = 0; frame < frames; ++frame) {
        void *mapped;
        VA(vaSyncBuffer(va, coded[frame], VA_TIMEOUT_INFINITE));
        VA(vaMapBuffer(va, coded[frame], &mapped));
        const VACodedBufferSegment *segment = mapped;
        CHECK(segment->size && !segment->next);
        CHECK(fwrite(segment->buf, 1, segment->size, coded_out) == segment->size);
        VA(vaUnmapBuffer(va, coded[frame]));
        VA(vaDestroyBuffer(va, coded[frame]));

        VA(vaGetImage(va, recon[frame], 0, 0, g.coded_width, g.coded_height, out.image_id));
        VA(vaMapBuffer(va, out.buf, &mapped));
        copy_pixels(&out, g, mapped, pixels, 0);
        CHECK(fwrite(pixels, 1, bytes, raw) == bytes);
        VA(vaUnmapBuffer(va, out.buf));
    }
    VA(vaDestroyImage(va, in.image_id));
    VA(vaDestroyImage(va, out.image_id));
    VA(vaDestroySurfaces(va, &source, 1));
    VA(vaDestroySurfaces(va, recon, frames));
    VA(vaTerminate(va));
    close(fd);
    free(pixels);
    CHECK(fclose(coded_out) == 0 && fclose(raw) == 0);
    return 0;
}
