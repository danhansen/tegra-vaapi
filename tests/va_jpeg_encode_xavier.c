// Check JPEG encoding with driver-generated headers and no reconstructed surface.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_jpeg.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define VA(x) do { VAStatus s_ = (x); if (s_ != VA_STATUS_SUCCESS) { \
    fprintf(stderr, "%s: %s\n", #x, vaErrorStr(s_)); exit(1); } } while (0)

static VAStatus submit(VADisplay va, VAContextID ctx, VASurfaceID source, VABufferID coded,
                       unsigned width, unsigned height, unsigned quality)
{
    VAEncPictureParameterBufferJPEG picture = {
        .reconstructed_picture = VA_INVALID_SURFACE, .picture_width = width, .picture_height = height,
        .coded_buf = coded, .sample_bit_depth = 8, .num_scan = 1, .num_components = 3,
        .component_id = {0, 1, 2}, .quantiser_table_selector = {0, 1, 1}, .quality = quality,
    };
    picture.pic_flags.bits.huffman = 1;
    picture.pic_flags.bits.interleaved = 1;
    VAEncSliceParameterBufferJPEG scan = {
        .num_components = 3,
        .components = {{0, 0, 0}, {1, 1, 1}, {2, 1, 1}},
    };
    VABufferID buffers[2];
    VA(vaCreateBuffer(va, ctx, VAEncPictureParameterBufferType, sizeof(picture), 1, &picture, buffers));
    VA(vaCreateBuffer(va, ctx, VAEncSliceParameterBufferType, sizeof(scan), 1, &scan, buffers + 1));
    VA(vaBeginPicture(va, ctx, source));
    VA(vaRenderPicture(va, ctx, buffers, 2));
    const VAStatus status = vaEndPicture(va, ctx);
    for (unsigned i = 0; i < 2; ++i)
        VA(vaDestroyBuffer(va, buffers[i]));
    return status;
}

int main(int argc, char **argv)
{
    CHECK(argc == 6);
    const unsigned width = atoi(argv[2]), height = atoi(argv[3]);
    CHECK((width == 320 && height == 240) || (width == 854 && height == 480));
    const int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    VADisplay va = vaGetDisplayDRM(fd);
    int major, minor;
    VA(vaInitialize(va, &major, &minor));
    VAConfigAttrib attrs[] = {{VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420},
                              {VAConfigAttribEncPackedHeaders, 0}};
    VAConfigID cfg;
    VA(vaCreateConfig(va, VAProfileJPEGBaseline, VAEntrypointEncPicture, attrs, 2, &cfg));
    VASurfaceID source;
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, width, height, &source, 1, NULL, 0));
    VAContextID ctx;
    VA(vaCreateContext(va, cfg, width, height, VA_PROGRESSIVE, &source, 1, &ctx));
    VA(vaDestroyConfig(va, cfg));

    VAImageFormat format = {.fourcc = VA_FOURCC_NV12};
    VAImage image;
    void *mapped;
    VA(vaCreateImage(va, &format, width, height, &image));
    VA(vaMapBuffer(va, image.buf, &mapped));
    FILE *input = fopen(argv[4], "rb");
    CHECK(input);
    unsigned char *pixels = mapped;
    for (unsigned plane = 0; plane < 2; ++plane)
        for (unsigned row = 0; row < (height >> plane); ++row) {
            unsigned char *line = pixels + image.offsets[plane] + row * image.pitches[plane];
            CHECK(fread(line, 1, width, input) == width);
        }
    CHECK(fclose(input) == 0);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaPutImage(va, source, image.image_id, 0, 0, width, height, 0, 0, width, height));
    VA(vaDestroyImage(va, image.image_id));

    VABufferID coded;
    VA(vaCreateBuffer(va, ctx, VAEncCodedBufferType, 3 * width * height, 1, NULL, &coded));
    CHECK(submit(va, ctx, source, coded, width, height, 0) == VA_STATUS_ERROR_INVALID_PARAMETER);
    VA(submit(va, ctx, source, coded, width, height, 90));
    VA(vaDestroyContext(va, ctx));
    VA(vaSyncSurface(va, source));
    VA(vaSyncBuffer(va, coded, VA_TIMEOUT_INFINITE));
    VA(vaMapBuffer(va, coded, &mapped));
    const VACodedBufferSegment *segment = mapped;
    CHECK(segment->size > 589 && !segment->next);
    FILE *out = fopen(argv[5], "wb");
    CHECK(out && fwrite(segment->buf, 1, segment->size, out) == segment->size && fclose(out) == 0);
    VA(vaUnmapBuffer(va, coded));
    VA(vaDestroyBuffer(va, coded));
    VA(vaDestroySurfaces(va, &source, 1));
    VA(vaTerminate(va));
    close(fd);
    return 0;
}
