// Build with cc -O2 benchmark-va-image-transfer.c $(pkg-config --cflags --libs libva-drm libva)
#include <va/va.h>
#include <va/va_drm.h>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void check(VAStatus status)
{
    if (status != VA_STATUS_SUCCESS) {
        fprintf(stderr, "%s\n", vaErrorStr(status));
        exit(EXIT_FAILURE);
    }
}

static double seconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        exit(EXIT_FAILURE);
    }
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void measure(VADisplay display, unsigned width, unsigned height)
{
    const unsigned iterations = 16;
    VAImageFormat format = {.fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12};
    VASurfaceID surface;
    VAImage input, output;
    check(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, width, height, &surface, 1, NULL, 0));
    check(vaCreateImage(display, &format, width, height, &input));
    check(vaCreateImage(display, &format, width, height, &output));
    uint8_t *pixels, *decoded;
    check(vaMapBuffer(display, input.buf, (void **)&pixels));
    for (uint32_t i = 0; i < input.data_size; ++i)
        pixels[i] = (uint8_t)(i * 103u + (i >> 13));
    check(vaUnmapBuffer(display, input.buf));

    // Warm both paths before measuring. The surface keeps its allocation.
    check(vaPutImage(display, surface, input.image_id, 0, 0, width, height, 0, 0, width, height));
    check(vaGetImage(display, surface, 0, 0, width, height, output.image_id));
    const double start = seconds();
    for (unsigned i = 0; i < iterations; ++i)
        check(vaPutImage(display, surface, input.image_id, 0, 0, width, height, 0, 0, width, height));
    const double uploaded = seconds();
    for (unsigned i = 0; i < iterations; ++i)
        check(vaGetImage(display, surface, 0, 0, width, height, output.image_id));
    const double downloaded = seconds();

    check(vaMapBuffer(display, input.buf, (void **)&pixels));
    check(vaMapBuffer(display, output.buf, (void **)&decoded));
    if (input.data_size != output.data_size || memcmp(pixels, decoded, input.data_size)) {
        fprintf(stderr, "%ux%u: round-trip pixels differ\n", width, height);
        exit(EXIT_FAILURE);
    }
    check(vaUnmapBuffer(display, output.buf));
    check(vaUnmapBuffer(display, input.buf));
    printf("%u,%u,%.3f,%.3f\n", width, height, 1000 * (uploaded - start) / iterations,
           1000 * (downloaded - uploaded) / iterations);
    check(vaDestroyImage(display, input.image_id));
    check(vaDestroyImage(display, output.image_id));
    check(vaDestroySurfaces(display, &surface, 1));
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s DRM_RENDER_NODE\n", argv[0]);
        return EXIT_FAILURE;
    }
    int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror(argv[1]);
        return EXIT_FAILURE;
    }
    VADisplay display = vaGetDisplayDRM(fd);
    int major, minor;
    check(vaInitialize(display, &major, &minor));
    puts("width,height,upload_ms,download_ms");
    measure(display, 854, 480);
    measure(display, 1280, 720);
    measure(display, 1920, 1080);
    measure(display, 3840, 2160);
    check(vaTerminate(display));
    close(fd);
    return EXIT_SUCCESS;
}
