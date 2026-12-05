// Run against the development driver through system libva on Tegra194.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>

#define CHECK(expression) do { \
    if (!(expression)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression); exit(1); } \
} while (0)

static void require_status(VAStatus status, const char *operation)
{
    if (status != VA_STATUS_SUCCESS) {
        fprintf(stderr, "%s: VA status 0x%x (%s)\n", operation, status, vaErrorStr(status));
        exit(1);
    }
}

#define VA(call) require_status((call), #call)

static void queue(VADisplay va, VAContextID ctx, VASurfaceID input, VASurfaceID output,
                  const VARectangle *source)
{
    VAProcPipelineParameterBuffer params = {.surface = input, .surface_region = source};
    VABufferID parameters;
    VA(vaCreateBuffer(va, ctx, VAProcPipelineParameterBufferType, sizeof(params), 1, &params,
                      &parameters));
    VA(vaBeginPicture(va, ctx, output));
    VA(vaRenderPicture(va, ctx, &parameters, 1));
    // The job retained the source and copied the accepted region by now.
    VA(vaDestroyBuffer(va, parameters));
    VA(vaEndPicture(va, ctx));
}

int main(int argc, char **argv)
{
    const char *node = argc > 1 ? argv[1] : "/dev/dri/renderD128";
    const int fd = open(node, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    VADisplay va = vaGetDisplayDRM(fd);
    CHECK(va != NULL);
    int major, minor;
    VA(vaInitialize(va, &major, &minor));
    CHECK(strstr(vaQueryVendorString(va), "Tegra194 Direct VIC") != NULL);
    const int profile_capacity = vaMaxNumProfiles(va);
    CHECK(profile_capacity >= 1 && profile_capacity <= 16);
    VAProfile profiles[16];
    int count = 0;
    VA(vaQueryConfigProfiles(va, profiles, &count));
    CHECK(count == 6 && count <= profile_capacity);
    CHECK(profiles[0] == VAProfileNone && profiles[1] == VAProfileH264ConstrainedBaseline &&
          profiles[2] == VAProfileH264Main && profiles[3] == VAProfileH264High &&
          profiles[4] == VAProfileHEVCMain && profiles[5] == VAProfileHEVCMain10);
    for (int index = 1; index < 6; ++index) {
        VAEntrypoint entrypoint[2];
        CHECK(vaMaxNumEntrypoints(va) <= 2);
        VA(vaQueryConfigEntrypoints(va, profiles[index], entrypoint, &count));
        CHECK((count == 1 || (count == 2 && index == 2)) && entrypoint[0] == VAEntrypointVLD);
        if (count == 2)
            CHECK(entrypoint[1] == VAEntrypointEncSlice);
    }

    VAConfigID config;
    VA(vaCreateConfig(va, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &config));
    VASurfaceAttrib sentinel = {.flags = 0x55aa};
    unsigned capacity = 1;
    CHECK(vaQuerySurfaceAttributes(va, config, &sentinel, &capacity) ==
          VA_STATUS_ERROR_MAX_NUM_EXCEEDED);
    CHECK(capacity >= 2 && sentinel.flags == 0x55aa);

    VASurfaceID surfaces[3];
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, 64, 32, surfaces, 3, NULL, 0));
    VAContextID first, second;
    VA(vaCreateContext(va, config, 0, 0, 0, NULL, 0, &first));
    VA(vaCreateContext(va, config, 0, 0, 0, NULL, 0, &second));
    VA(vaDestroyConfig(va, config));
    VAImage image;
    VAImageFormat format = {.fourcc = VA_FOURCC_NV12};
    VA(vaCreateImage(va, &format, 64, 32, &image));
    unsigned char expected[64 * 32 * 3 / 2];
    for (unsigned index = 0; index < sizeof(expected); ++index)
        expected[index] = 16 + (index * 73U) % 219;
    void *pixels;
    VA(vaMapBuffer(va, image.buf, &pixels));
    CHECK(vaDestroyImage(va, image.image_id) == VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(image.data_size == sizeof(expected));
    memcpy(pixels, expected, sizeof(expected));
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaPutImage(va, surfaces[0], image.image_id, 0, 0, 64, 32, 0, 0, 64, 32));
    queue(va, first, surfaces[0], surfaces[1], NULL);
    queue(va, second, surfaces[1], surfaces[2], NULL);

    const VARectangle region = {.x = 8, .y = 6, .width = 32, .height = 16};
    VASurfaceID cropped;
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, region.width, region.height, &cropped, 1, NULL, 0));
    queue(va, second, surfaces[2], cropped, &region);

    const VAStatus polled = vaSyncSurface2(va, surfaces[2], 0);
    CHECK(polled == VA_STATUS_SUCCESS || polled == VA_STATUS_ERROR_TIMEDOUT);
    VA(vaDestroyContext(va, first));
    VA(vaDestroyContext(va, second));
    VA(vaDestroySurfaces(va, surfaces, 2));
    VASurfaceStatus status;
    CHECK(vaQuerySurfaceStatus(va, surfaces[0], &status) == VA_STATUS_ERROR_INVALID_SURFACE);
    VA(vaSyncSurface(va, surfaces[2]));
    VA(vaDestroyImage(va, image.image_id));
    VA(vaCreateImage(va, &format, 64, 32, &image));
    VA(vaMapBuffer(va, image.buf, &pixels));
    memset(pixels, 0xff, image.data_size);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaGetImage(va, surfaces[2], 0, 0, 64, 32, image.image_id));
    VA(vaMapBuffer(va, image.buf, &pixels));
    CHECK(memcmp(pixels, expected, sizeof(expected)) == 0);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaDestroyImage(va, image.image_id));
    VA(vaDestroySurfaces(va, surfaces + 2, 1));

    VA(vaCreateImage(va, &format, region.width, region.height, &image));
    VA(vaGetImage(va, cropped, 0, 0, region.width, region.height, image.image_id));
    VA(vaMapBuffer(va, image.buf, &pixels));
    for (unsigned y = 0; y < region.height; ++y)
        CHECK(memcmp((char *)pixels + image.pitches[0] * y,
                     expected + 64 * (y + region.y) + region.x, region.width) == 0);
    for (unsigned y = 0; y < region.height / 2; ++y)
        CHECK(memcmp((char *)pixels + image.offsets[1] + image.pitches[1] * y,
                     expected + 64 * (32 + y + region.y / 2) + region.x, region.width) == 0);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaDestroyImage(va, image.image_id));
    VA(vaDestroySurfaces(va, &cropped, 1));
    VA(vaTerminate(va));
    close(fd);
    puts("Verified queued NV12 dependency, early ID retirement, capability bounds and exact NV12 crop");
    return 0;
}
