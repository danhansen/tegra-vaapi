// Build with cc -O2 benchmark-va-buffer-create.c -lva-drm -lva.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>

static void check(VAStatus status)
{
    if (status != VA_STATUS_SUCCESS) {
        fprintf(stderr, "%s\n", vaErrorStr(status));
        exit(1);
    }
}

static double seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec * 1e-9;
}

int main(void)
{
    int fd = open("/dev/dri/renderD128", O_RDWR);
    if (fd < 0)
        return 1;
    VADisplay display = vaGetDisplayDRM(fd);
    int major, minor;
    check(vaInitialize(display, &major, &minor));
    VAConfigID config;
    VAContextID ctx;
    check(vaCreateConfig(display, VAProfileH264Main, VAEntrypointVLD, NULL, 0, &config));
    check(vaCreateContext(display, config, 1280, 720, VA_PROGRESSIVE, NULL, 0, &ctx));
    const unsigned sizes[] = {1024, 16384, 262144, 3145728};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        const unsigned bytes = sizes[i];
        unsigned char *src = malloc(bytes);
        if (!src)
            return 1;
        memset(src, 0x5a, bytes);
        // Exercise initialized and zero-filled buffers before measuring.
        for (int supplied = 1; supplied >= 0; --supplied) {
            VABufferID id;
            void *mapped;
            check(vaCreateBuffer(display, ctx, VASliceDataBufferType, bytes, 1, supplied ? src : NULL, &id));
            check(vaMapBuffer(display, id, &mapped));
            for (unsigned j = 0; j < bytes; ++j)
                if (((unsigned char *)mapped)[j] != (supplied ? 0x5a : 0))
                    return 1;
            check(vaUnmapBuffer(display, id));
            check(vaDestroyBuffer(display, id));
        }
        const unsigned repeats = 128 * 1024 * 1024 / bytes;
        double begin = seconds();
        for (unsigned n = 0; n < repeats; ++n) {
            VABufferID id;
            check(vaCreateBuffer(display, ctx, VASliceDataBufferType, bytes, 1, src, &id));
            check(vaDestroyBuffer(display, id));
        }
        printf("%u %.3f\n", bytes, (seconds() - begin) * 1e6 / repeats);
        free(src);
    }
    check(vaDestroyContext(display, ctx));
    check(vaDestroyConfig(display, config));
    check(vaTerminate(display));
    close(fd);
    return 0;
}
