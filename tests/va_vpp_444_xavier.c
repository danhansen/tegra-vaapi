#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define VA(x) do { VAStatus status = (x); if (status != VA_STATUS_SUCCESS) { \
    fprintf(stderr, "%s: %s\n", #x, vaErrorStr(status)); exit(1); } } while (0)

static void fill(VADisplay va, const VAImage *image, int ten_bit)
{
    void *mapped;
    VA(vaMapBuffer(va, image->buf, &mapped));
    unsigned char *raw = mapped;
    for (unsigned y = 0; y < 240; ++y) {
        for (unsigned x = 0; x < 320; ++x) {
            const unsigned luma = x >= 160 ? 144 : 96;
            const unsigned cb = y >= 120 ? 60 : 48;
            const unsigned cr = y >= 120 ? 188 : 176;
            if (ten_bit) {
                const uint32_t word = (cb << 2) | (luma << 12) | (cr << 22) | (3U << 30);
                memcpy(raw + image->offsets[0] + y * image->pitches[0] + 4 * x, &word, sizeof(word));
            } else {
                raw[image->offsets[0] + y * image->pitches[0] + x] = luma;
                raw[image->offsets[1] + y * image->pitches[1] + x] = cb;
                raw[image->offsets[2] + y * image->pitches[2] + x] = cr;
            }
        }
    }
    VA(vaUnmapBuffer(va, image->buf));
}

int main(int argc, char **argv)
{
    if ((argc != 5 && (argc != 6 || strcmp(argv[5], "pc709-tv601"))) ||
        (strcmp(argv[2], "8") && strcmp(argv[2], "10"))) {
        fprintf(stderr, "usage: %s RENDER_NODE 8|10 TRANSFORM OUTPUT_NV12 [pc709-tv601]\n", argv[0]);
        return 2;
    }
    static const struct {
        const char *name;
        unsigned rotation, mirror;
    } operations[] = {
        {"clock", VA_ROTATION_90, VA_MIRROR_NONE},
        {"cclock", VA_ROTATION_270, VA_MIRROR_NONE},
        {"reversal", VA_ROTATION_180, VA_MIRROR_NONE},
        {"hflip", VA_ROTATION_NONE, VA_MIRROR_HORIZONTAL},
        {"vflip", VA_ROTATION_NONE, VA_MIRROR_VERTICAL},
        {"transpose", VA_ROTATION_90, VA_MIRROR_HORIZONTAL},
        {"invtranspose", VA_ROTATION_90, VA_MIRROR_VERTICAL},
    };
    unsigned selected = 0;
    while (selected < sizeof(operations) / sizeof(operations[0]) &&
           strcmp(argv[3], operations[selected].name))
        ++selected;
    CHECK(selected < sizeof(operations) / sizeof(operations[0]));
    const unsigned rotation = operations[selected].rotation, mirror = operations[selected].mirror;
    const int transpose = rotation == VA_ROTATION_90 || rotation == VA_ROTATION_270;
    const unsigned width = transpose ? 120 : 160, height = transpose ? 160 : 120;
    const int ten_bit = !strcmp(argv[2], "10");
    const int fd = open(argv[1], O_RDWR);
    CHECK(fd >= 0);

    VADisplay va = vaGetDisplayDRM(fd);
    int major, minor;
    VA(vaInitialize(va, &major, &minor));
    VAConfigID config;
    VAContextID context;
    VASurfaceID source, output;
    VA(vaCreateConfig(va, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &config));
    VA(vaCreateContext(va, config, 0, 0, 0, NULL, 0, &context));
    VA(vaCreateSurfaces(va, ten_bit ? VA_RT_FORMAT_YUV444_10 : VA_RT_FORMAT_YUV444,
                        320, 240, &source, 1, NULL, 0));
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, width, height, &output, 1, NULL, 0));

    VAImageFormat source_format = {.fourcc = ten_bit ? VA_FOURCC_Y410 : VA_FOURCC_444P};
    VAImage source_image;
    VA(vaCreateImage(va, &source_format, 320, 240, &source_image));
    fill(va, &source_image, ten_bit);
    VA(vaPutImage(va, source, source_image.image_id, 0, 0, 320, 240, 0, 0, 320, 240));
    VA(vaDestroyImage(va, source_image.image_id));

    VAProcPipelineParameterBuffer params = {.surface = source, .rotation_state = rotation, .mirror_state = mirror};
    if (argc == 6) {
        params.surface_color_standard = VAProcColorStandardBT709;
        params.output_color_standard = VAProcColorStandardBT601;
        params.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
        params.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
    }
    VABufferID buffer;
    VA(vaCreateBuffer(va, context, VAProcPipelineParameterBufferType, sizeof(params), 1, &params, &buffer));
    VA(vaBeginPicture(va, context, output));
    VA(vaRenderPicture(va, context, &buffer, 1));
    VA(vaEndPicture(va, context));
    VA(vaSyncSurface(va, output));
    VA(vaDestroyBuffer(va, buffer));

    VAImageFormat output_format = {.fourcc = VA_FOURCC_NV12};
    VAImage output_image;
    VA(vaCreateImage(va, &output_format, width, height, &output_image));
    VA(vaGetImage(va, output, 0, 0, width, height, output_image.image_id));
    void *mapped;
    VA(vaMapBuffer(va, output_image.buf, &mapped));
    FILE *raw = fopen(argv[4], "wb");
    CHECK(raw);
    for (unsigned plane = 0; plane < 2; ++plane) {
        const unsigned char *pixels = (unsigned char *)mapped + output_image.offsets[plane];
        for (unsigned y = 0; y < height / (plane + 1); ++y)
            CHECK(fwrite(pixels + y * output_image.pitches[plane], 1, width, raw) == width);
    }
    CHECK(fclose(raw) == 0);
    VA(vaUnmapBuffer(va, output_image.buf));
    VA(vaDestroyImage(va, output_image.image_id));
    VA(vaDestroySurfaces(va, &output, 1));
    VA(vaDestroySurfaces(va, &source, 1));
    VA(vaDestroyContext(va, context));
    VA(vaDestroyConfig(va, config));
    VA(vaTerminate(va));
    close(fd);
    return 0;
}
