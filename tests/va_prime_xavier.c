// The PRIME2 buffers are deliberately offset inside larger linear objects.
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

#if __has_include(<drm_fourcc.h>)
#include <drm_fourcc.h>
#else
#include <drm/drm_fourcc.h>
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define VA(x) do { VAStatus s_ = (x); if (s_ != VA_STATUS_SUCCESS) { \
    fprintf(stderr, "%s: %s\n", #x, vaErrorStr(s_)); exit(1); } } while (0)

enum { width = 320, height = 240 };

#include "va_prime_fixture.h"

static uint16_t sample(unsigned x, unsigned y, unsigned plane, int high)
{
    uint16_t base = (plane ? 96 : 32) + ((x * 7 + y * 13) % 96);
    return high ? (base * 4 + ((x + y) % 4)) << 6 : base;
}

static void pixels(unsigned char *map, unsigned pitch, const unsigned *offsets, int high, int write_pixels)
{
    for (unsigned plane = 0; plane < 2; ++plane)
        for (unsigned y = 0; y < ((unsigned)height >> plane); ++y)
            for (unsigned x = 0; x < width; ++x) {
                const uint16_t expected = sample(x, y, plane, high);
                unsigned char *p = map + offsets[plane] + y * pitch + x * (high ? 2 : 1);
                if (write_pixels) {
                    *p = expected & 255;
                    if (high)
                        p[1] = expected >> 8;
                } else {
                    CHECK(*p == (expected & 255));
                    if (high)
                        CHECK(p[1] == expected >> 8);
                }
            }
}

static void cpu_sync(int fd, uint64_t flags)
{
    struct dma_buf_sync sync = {.flags = flags};
    CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 3 && (!strcmp(argv[2], "8") || !strcmp(argv[2], "10")));
    const int high = !strcmp(argv[2], "10");
    const unsigned format = high ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
    int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    VADisplay va = vaGetDisplayDRM(fd);
    int major, minor;
    VA(vaInitialize(va, &major, &minor));
    VADRMPRIMESurfaceDescriptor in = prime_fixture_object(va, format, width, height), out = prime_fixture_object(va, format, width, height);
    CHECK(in.objects[0].drm_format_modifier == DRM_FORMAT_MOD_LINEAR);
    int in_fd = in.objects[0].fd, out_fd = out.objects[0].fd;
    VASurfaceID source, dest, unused;

    VADRMPRIMESurfaceDescriptor bad = in;
    bad.objects[0].size++;
    CHECK(prime_fixture_import(va, format, &bad, &unused) == VA_STATUS_ERROR_INVALID_PARAMETER);
    bad = in;
    bad.layers[0].offset[1] = bad.layers[0].offset[0];
    CHECK(prime_fixture_import(va, format, &bad, &unused) == VA_STATUS_ERROR_INVALID_PARAMETER);
    bad = in;
    bad.objects[0].drm_format_modifier = DRM_FORMAT_MOD_INVALID;
    CHECK(prime_fixture_import(va, format, &bad, &unused) == VA_STATUS_ERROR_INVALID_PARAMETER);

    VA(prime_fixture_import(va, format, &in, &source));
    const unsigned out_uv = out.layers[0].offset[1];
    const unsigned stride = out.layers[0].pitch[0];
    out.num_layers = 2;
    out.layers[0].num_planes = 1;
    out.layers[0].drm_format = high ? DRM_FORMAT_R16 : DRM_FORMAT_R8;
    out.layers[1].num_planes = 1;
    out.layers[1].drm_format = high ? DRM_FORMAT_GR1616 : DRM_FORMAT_GR88;
    out.layers[1].offset[0] = out_uv;
    out.layers[1].pitch[0] = stride;
    VA(prime_fixture_import(va, format, &out, &dest));
    close(in_fd);
    close(out_fd);

    VAImageFormat image_format = {.fourcc = in.fourcc};
    VAImage image;
    VA(vaCreateImage(va, &image_format, width, height, &image));
    CHECK(image.pitches[0] == image.pitches[1]);
    void *map;
    VA(vaMapBuffer(va, image.buf, &map));
    pixels(map, image.pitches[0], image.offsets, high, 1);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaPutImage(va, source, image.image_id, 0, 0, width, height, 0, 0, width, height));

    VAConfigID cfg;
    VAContextID vpp;
    VA(vaCreateConfig(va, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &cfg));
    VA(vaCreateContext(va, cfg, width, height, VA_PROGRESSIVE, &dest, 1, &vpp));
    VAProcPipelineParameterBuffer parameters = {.surface = source};
    VABufferID job;
    VA(vaBeginPicture(va, vpp, dest));
    VA(vaCreateBuffer(va, vpp, VAProcPipelineParameterBufferType, sizeof(parameters), 1, &parameters, &job));
    VA(vaRenderPicture(va, vpp, &job, 1));
    VA(vaEndPicture(va, vpp));
    VA(vaSyncSurface(va, dest));
    VA(vaDestroyBuffer(va, job));
    VA(vaDestroyContext(va, vpp));
    VA(vaDestroyConfig(va, cfg));

    VADRMPRIMESurfaceDescriptor actual;
    VA(vaExportSurfaceHandle(va, dest, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                            VA_EXPORT_SURFACE_SEPARATE_LAYERS | VA_EXPORT_SURFACE_READ_ONLY, &actual));
    CHECK(actual.num_objects == 1 && actual.num_layers == 2 && actual.fourcc == image_format.fourcc);
    CHECK(actual.layers[0].offset[0] == out.layers[0].offset[0] && actual.layers[1].offset[0] == out_uv);
    CHECK(actual.layers[0].pitch[0] == stride && actual.layers[1].pitch[0] == stride);

    VA(vaGetImage(va, dest, 0, 0, width, height, image.image_id));
    VA(vaMapBuffer(va, image.buf, &map));
    pixels(map, image.pitches[0], image.offsets, high, 0);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaDestroyImage(va, image.image_id));
    VA(vaDestroySurfaces(va, &source, 1));
    VA(vaDestroySurfaces(va, &dest, 1));
    VA(vaTerminate(va));
    close(fd);

    int exported = actual.objects[0].fd;
    map = mmap(NULL, actual.objects[0].size, PROT_READ, MAP_SHARED, exported, 0);
    CHECK(map != MAP_FAILED);
    unsigned offsets[] = {actual.layers[0].offset[0], out_uv};
    cpu_sync(exported, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    pixels(map, stride, offsets, high, 0);
    cpu_sync(exported, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    CHECK(munmap(map, actual.objects[0].size) == 0);
    close(exported);
    printf("%s shared import, VIC copy, image readback and export lifetime agree byte for byte.\n",
           high ? "P010" : "NV12");
    return 0;
}
