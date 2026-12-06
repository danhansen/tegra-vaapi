// Check VP9 encode and reconstruction lifetime through stock libva.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_vp9.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define VA(x) do { VAStatus s_ = (x); if (s_ != VA_STATUS_SUCCESS) { \
    fprintf(stderr, "%s: %s\n", #x, vaErrorStr(s_)); exit(1); } } while (0)

enum { frames = 8, gop = 4 };

struct geometry {
    unsigned width, height, coded_width, coded_height;
};

static VAStatus submit(VADisplay va, VAContextID ctx, struct geometry g, VASurfaceID source,
                       VASurfaceID recon, VASurfaceID reference, VABufferID coded,
                       unsigned frame, unsigned quantizer)
{
    const int key = frame % gop == 0;
    VAEncSequenceParameterBufferVP9 seq = {
        .max_frame_width = g.width, .max_frame_height = g.height, .intra_period = gop,
    };
    VAEncPictureParameterBufferVP9 picture = {
        .frame_width_src = g.width, .frame_width_dst = g.width,
        .frame_height_src = g.height, .frame_height_dst = g.height,
        .reconstructed_frame = recon, .coded_buf = coded, .refresh_frame_flags = 0xff,
        .luma_ac_qindex = quantizer, .filter_level = 11,
    };
    picture.pic_flags.bits.frame_type = !key;
    picture.pic_flags.bits.show_frame = 1;
    picture.pic_flags.bits.error_resilient_mode = frame < gop;
    picture.ref_flags.bits.force_kf = key;
    picture.ref_flags.bits.ref_frame_ctrl_l0 = !key;
    for (unsigned i = 0; i < 8; ++i)
        picture.reference_frames[i] = VA_INVALID_SURFACE;
    if (!key)
        picture.reference_frames[0] = reference;
    VABufferID buffers[2];
    unsigned count = 0;
    if (key)
        VA(vaCreateBuffer(va, ctx, VAEncSequenceParameterBufferType, sizeof(seq), 1, &seq, &buffers[count++]));
    VA(vaCreateBuffer(va, ctx, VAEncPictureParameterBufferType, sizeof(picture), 1, &picture, &buffers[count++]));
    VA(vaBeginPicture(va, ctx, source));
    VA(vaRenderPicture(va, ctx, buffers, count));
    VAStatus result = vaEndPicture(va, ctx);
    for (unsigned i = 0; i < count; ++i)
        VA(vaDestroyBuffer(va, buffers[i]));
    return result;
}

static void put_le(unsigned char *buf, unsigned offset, unsigned value, unsigned size)
{
    for (unsigned i = 0; i < size; ++i)
        buf[offset + i] = value >> (8 * i);
}

int main(int argc, char **argv)
{
    CHECK(argc == 7 || argc == 8);
    const unsigned qindex = argc == 8 ? strtoul(argv[7], NULL, 10) : 80;
    CHECK(qindex > 0 && qindex <= 255);
    const unsigned width = atoi(argv[2]), height = atoi(argv[3]);
    CHECK(width >= 320 && width <= 3840 && height >= 240 && height <= 2160 && (width | height) % 2 == 0);
    const struct geometry g = {width, height, (width + 63) & ~63U, (height + 63) & ~63U};
    FILE *input = fopen(argv[4], "rb"), *stream = fopen(argv[5], "wb"), *raw = fopen(argv[6], "wb");
    CHECK(input && stream && raw);
    int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    VADisplay va = vaGetDisplayDRM(fd);
    int major, minor;
    VA(vaInitialize(va, &major, &minor));
    VAConfigAttrib attr = {VAConfigAttribRateControl, VA_RC_CQP};
    VAConfigID cfg;
    VA(vaCreateConfig(va, VAProfileVP9Profile0, VAEntrypointEncSlice, &attr, 1, &cfg));
    VASurfaceID source, recon[frames];
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, width, height, &source, 1, NULL, 0));
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, g.coded_width, g.coded_height, recon, frames, NULL, 0));
    VAContextID ctx;
    VA(vaCreateContext(va, cfg, width, height, VA_PROGRESSIVE, recon, frames, &ctx));
    VA(vaDestroyConfig(va, cfg));
    VAImageFormat format = {.fourcc = VA_FOURCC_NV12};
    VAImage in, out;
    VA(vaCreateImage(va, &format, width, height, &in));
    VA(vaCreateImage(va, &format, g.coded_width, g.coded_height, &out));

    VABufferID coded[frames];
    for (unsigned i = 0; i < frames; ++i) {
        VA(vaCreateBuffer(va, ctx, VAEncCodedBufferType, 3 * g.coded_width * g.coded_height + 65536,
                          1, NULL, &coded[i]));
        void *mapped;
        VA(vaMapBuffer(va, in.buf, &mapped));
        unsigned char *data = mapped;
        for (unsigned plane = 0; plane < 2; ++plane)
            for (unsigned row = 0; row < (height >> plane); ++row) {
                unsigned char *dst = data + in.offsets[plane] + row * in.pitches[plane];
                CHECK(fread(dst, 1, width, input) == width);
            }
        VA(vaUnmapBuffer(va, in.buf));
        VA(vaPutImage(va, source, in.image_id, 0, 0, width, height, 0, 0, width, height));
        if (!i)
            CHECK(submit(va, ctx, g, source, recon[i], VA_INVALID_SURFACE, coded[i], i, 0) ==
                  VA_STATUS_ERROR_INVALID_PARAMETER);
        VA(submit(va, ctx, g, source, recon[i], i % gop ? recon[i - 1] : VA_INVALID_SURFACE, coded[i], i, qindex));
    }
    CHECK(fgetc(input) == EOF && fclose(input) == 0);
    VA(vaDestroyContext(va, ctx));
    VA(vaDestroySurfaces(va, &source, 1));

    unsigned char ivf[32] = {'D', 'K', 'I', 'F', 0, 0, 32, 0, 'V', 'P', '9', '0'};
    put_le(ivf, 12, width, 2);
    put_le(ivf, 14, height, 2);
    put_le(ivf, 16, 24, 4);
    put_le(ivf, 20, 1, 4);
    put_le(ivf, 24, frames, 4);
    CHECK(fwrite(ivf, 1, sizeof(ivf), stream) == sizeof(ivf));
    for (unsigned i = 0; i < frames; ++i) {
        void *mapped;
        VA(vaSyncBuffer(va, coded[i], VA_TIMEOUT_INFINITE));
        VA(vaMapBuffer(va, coded[i], &mapped));
        const VACodedBufferSegment *segment = mapped;
        CHECK(segment->size && !segment->next);
        unsigned char header[12] = {0};
        put_le(header, 0, segment->size, 4);
        put_le(header, 4, i, 4);
        CHECK(fwrite(header, 1, sizeof(header), stream) == sizeof(header));
        CHECK(fwrite(segment->buf, 1, segment->size, stream) == segment->size);
        VA(vaUnmapBuffer(va, coded[i]));
        VA(vaDestroyBuffer(va, coded[i]));
        VA(vaGetImage(va, recon[i], 0, 0, g.coded_width, g.coded_height, out.image_id));
        VA(vaMapBuffer(va, out.buf, &mapped));
        const unsigned char *data = mapped;
        for (unsigned plane = 0; plane < 2; ++plane)
            for (unsigned row = 0; row < (height >> plane); ++row) {
                const unsigned char *src = data + out.offsets[plane] + row * out.pitches[plane];
                CHECK(fwrite(src, 1, width, raw) == width);
            }
        VA(vaUnmapBuffer(va, out.buf));
    }
    CHECK(fclose(stream) == 0 && fclose(raw) == 0);
    VA(vaDestroySurfaces(va, recon, frames));
    VA(vaDestroyImage(va, in.image_id));
    VA(vaDestroyImage(va, out.image_id));
    VA(vaTerminate(va));
    close(fd);
    return 0;
}
