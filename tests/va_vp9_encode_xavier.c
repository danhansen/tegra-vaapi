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

enum { frames = 8, gop = 4, rate_period = 8, phase_frames = 161, rate_frames = 3 * phase_frames };

struct geometry {
    unsigned width, height, coded_width, coded_height;
};

static VAStatus submit(VADisplay va, VAContextID ctx, struct geometry g, VASurfaceID source,
                       VASurfaceID recon, VASurfaceID reference, VABufferID coded,
                       unsigned frame, unsigned period, unsigned quantizer,
                       const VAEncMiscParameterRateControl *rate)
{
    const int key = frame % period == 0;
    VAEncSequenceParameterBufferVP9 seq = {
        .max_frame_width = g.width, .max_frame_height = g.height, .intra_period = period,
    };
    VAEncPictureParameterBufferVP9 picture = {
        .frame_width_src = g.width, .frame_width_dst = g.width,
        .frame_height_src = g.height, .frame_height_dst = g.height,
        .reconstructed_frame = recon, .coded_buf = coded, .refresh_frame_flags = 0xff,
        .luma_ac_qindex = quantizer, .filter_level = 11,
    };
    picture.pic_flags.bits.frame_type = !key;
    picture.pic_flags.bits.show_frame = 1;
    picture.pic_flags.bits.error_resilient_mode = frame < period;
    picture.ref_flags.bits.force_kf = key;
    picture.ref_flags.bits.ref_frame_ctrl_l0 = !key;
    for (unsigned i = 0; i < 8; ++i)
        picture.reference_frames[i] = VA_INVALID_SURFACE;
    if (!key)
        picture.reference_frames[0] = reference;
    VABufferID buffers[3];
    unsigned count = 0;
    if (key)
        VA(vaCreateBuffer(va, ctx, VAEncSequenceParameterBufferType, sizeof(seq), 1, &seq, &buffers[count++]));
    VA(vaCreateBuffer(va, ctx, VAEncPictureParameterBufferType, sizeof(picture), 1, &picture, &buffers[count++]));
    if (rate) {
        struct {
            VAEncMiscParameterType type;
            VAEncMiscParameterRateControl value;
        } misc = {VAEncMiscParameterTypeRateControl, *rate};
        VA(vaCreateBuffer(va, ctx, VAEncMiscParameterBufferType, sizeof(misc), 1, &misc, &buffers[count++]));
    }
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


static void upload_picture(VADisplay va, VASurfaceID source, const VAImage *image, FILE *input,
                           struct geometry g)
{
    void *mapped;
    VA(vaMapBuffer(va, image->buf, &mapped));
    for (unsigned plane = 0; plane < 2; ++plane)
        for (unsigned row = 0; row < (g.height >> plane); ++row) {
            unsigned char *dst = (unsigned char *)mapped + image->offsets[plane] + row * image->pitches[plane];
            CHECK(fread(dst, 1, g.width, input) == g.width);
        }
    VA(vaUnmapBuffer(va, image->buf));
    VA(vaPutImage(va, source, image->image_id, 0, 0, g.width, g.height, 0, 0, g.width, g.height));
}

static void write_ivf_header(FILE *stream, struct geometry g, unsigned pictures)
{
    unsigned char ivf[32] = {'D', 'K', 'I', 'F', 0, 0, 32, 0, 'V', 'P', '9', '0'};
    put_le(ivf, 12, g.width, 2);
    put_le(ivf, 14, g.height, 2);
    put_le(ivf, 16, 24, 4);
    put_le(ivf, 20, 1, 4);
    put_le(ivf, 24, pictures, 4);
    CHECK(fwrite(ivf, 1, sizeof(ivf), stream) == sizeof(ivf));
}

static void write_picture(VADisplay va, VABufferID coded, VASurfaceID recon, const VAImage *image,
                          FILE *stream, FILE *raw, struct geometry g, unsigned frame)
{
    void *mapped;
    VA(vaSyncBuffer(va, coded, VA_TIMEOUT_INFINITE));
    VA(vaMapBuffer(va, coded, &mapped));
    const VACodedBufferSegment *segment = mapped;
    CHECK(segment->size && !segment->next);
    unsigned char header[12] = {0};
    put_le(header, 0, segment->size, 4);
    put_le(header, 4, frame, 4);
    CHECK(fwrite(header, 1, sizeof(header), stream) == sizeof(header));
    CHECK(fwrite(segment->buf, 1, segment->size, stream) == segment->size);
    VA(vaUnmapBuffer(va, coded));
    VA(vaDestroyBuffer(va, coded));
    VA(vaGetImage(va, recon, 0, 0, g.coded_width, g.coded_height, image->image_id));
    VA(vaMapBuffer(va, image->buf, &mapped));
    for (unsigned plane = 0; plane < 2; ++plane)
        for (unsigned row = 0; row < (g.height >> plane); ++row) {
            const unsigned char *src = (unsigned char *)mapped + image->offsets[plane] + row * image->pitches[plane];
            CHECK(fwrite(src, 1, g.width, raw) == g.width);
        }
    VA(vaUnmapBuffer(va, image->buf));
}

static void rate_switch(VADisplay va, VAContextID ctx, unsigned mode, struct geometry g, VASurfaceID source,
                        const VASurfaceID recon[], const VAImage *in, const VAImage *out,
                        FILE *input, FILE *stream, FILE *raw)
{
    const long frame_bytes = 3L * g.width * g.height / 2;
    CHECK(fseek(input, 0, SEEK_END) == 0);
    const long input_bytes = ftell(input);
    CHECK(input_bytes >= frame_bytes && input_bytes % frame_bytes == 0);
    const long input_frames = input_bytes / frame_bytes;
    write_ivf_header(stream, g, rate_frames);
    for (unsigned i = 0; i < rate_frames; ++i) {
        if (i % input_frames == 0)
            rewind(input);
        upload_picture(va, source, in, input, g);

        VABufferID coded;
        VA(vaCreateBuffer(va, ctx, VAEncCodedBufferType, 3 * g.coded_width * g.coded_height + 65536,
                          1, NULL, &coded));
        const int high = i / phase_frames == 1;
        VAEncMiscParameterRateControl rate = {.window_size = 2000, .target_percentage = 100};
        if (mode == VA_RC_CBR)
            rate.bits_per_second = high ? 600000 : 300000;
        else {
            rate.bits_per_second = 800000;
            rate.target_percentage = high ? 80 : 40;
        }
        VA(submit(va, ctx, g, source, recon[i % 2], i % rate_period ? recon[(i - 1) % 2] : VA_INVALID_SURFACE,
                  coded, i, rate_period, 80, i % phase_frames == 0 ? &rate : NULL));
        write_picture(va, coded, recon[i % 2], out, stream, raw, g, i);
    }
}

int main(int argc, char **argv)
{
    CHECK(argc == 7 || argc == 8);
    unsigned mode = VA_RC_CQP;
    if (argc == 8 && !strcmp(argv[7], "--rate-switch-cbr"))
        mode = VA_RC_CBR;
    if (argc == 8 && !strcmp(argv[7], "--rate-switch-vbr"))
        mode = VA_RC_VBR;
    const unsigned qindex = argc == 8 && mode == VA_RC_CQP ? strtoul(argv[7], NULL, 10) : 80;
    const unsigned recon_count = mode == VA_RC_CQP ? frames : 2;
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
    VAConfigAttrib attr = {VAConfigAttribRateControl, mode};
    VAConfigID cfg;
    VA(vaCreateConfig(va, VAProfileVP9Profile0, VAEntrypointEncSlice, &attr, 1, &cfg));
    VASurfaceID source, recon[frames];
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, width, height, &source, 1, NULL, 0));
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, g.coded_width, g.coded_height, recon, recon_count, NULL, 0));
    VAContextID ctx;
    VA(vaCreateContext(va, cfg, width, height, VA_PROGRESSIVE, recon, recon_count, &ctx));
    VA(vaDestroyConfig(va, cfg));
    VAImageFormat format = {.fourcc = VA_FOURCC_NV12};
    VAImage in, out;
    VA(vaCreateImage(va, &format, width, height, &in));
    VA(vaCreateImage(va, &format, g.coded_width, g.coded_height, &out));

    if (mode == VA_RC_CQP) {
        VABufferID coded[frames];
        for (unsigned i = 0; i < frames; ++i) {
            VA(vaCreateBuffer(va, ctx, VAEncCodedBufferType, 3 * g.coded_width * g.coded_height + 65536,
                              1, NULL, &coded[i]));
            upload_picture(va, source, &in, input, g);
            if (!i)
                CHECK(submit(va, ctx, g, source, recon[i], VA_INVALID_SURFACE, coded[i], i, gop, 0, NULL) ==
                      VA_STATUS_ERROR_INVALID_PARAMETER);
            VA(submit(va, ctx, g, source, recon[i], i % gop ? recon[i - 1] : VA_INVALID_SURFACE,
                      coded[i], i, gop, qindex, NULL));
        }
        CHECK(fgetc(input) == EOF);
        VA(vaDestroyContext(va, ctx));
        VA(vaDestroySurfaces(va, &source, 1));
        write_ivf_header(stream, g, frames);
        for (unsigned i = 0; i < frames; ++i)
            write_picture(va, coded[i], recon[i], &out, stream, raw, g, i);
    } else {
        rate_switch(va, ctx, mode, g, source, recon, &in, &out, input, stream, raw);
        VA(vaDestroyContext(va, ctx));
        VA(vaDestroySurfaces(va, &source, 1));
    }
    CHECK(fclose(input) == 0);
    CHECK(fclose(stream) == 0 && fclose(raw) == 0);
    VA(vaDestroySurfaces(va, recon, recon_count));
    VA(vaDestroyImage(va, in.image_id));
    VA(vaDestroyImage(va, out.image_id));
    VA(vaTerminate(va));
    close(fd);
    return 0;
}
