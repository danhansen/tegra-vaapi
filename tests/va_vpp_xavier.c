// Run against the development driver through system libva on Tegra194.
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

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
                  const VARectangle *source, unsigned rotation)
{
    VAProcPipelineParameterBuffer params = {.surface = input, .surface_region = source, .rotation_state = rotation};
    VABufferID parameters;
    VA(vaCreateBuffer(va, ctx, VAProcPipelineParameterBufferType, sizeof(params), 1, &params,
                      &parameters));
    VA(vaBeginPicture(va, ctx, output));
    VA(vaRenderPicture(va, ctx, &parameters, 1));
    // The job retained the source and copied the accepted region by now.
    VA(vaDestroyBuffer(va, parameters));
    VA(vaEndPicture(va, ctx));
}

static void check_p010(VADisplay va)
{
    enum { w = 320, h = 32, samples = w * h * 3 / 2 };
    VAImageFormat f8 = {.fourcc = VA_FOURCC_NV12};
    VAImageFormat f10 = {.fourcc = VA_FOURCC_P010};
    VAImage image8, image10;
    VASurfaceID surface;
    VA(vaCreateImage(va, &f8, w, h, &image8));
    VA(vaCreateImage(va, &f10, w, h, &image10));
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420_10, w, h, &surface, 1, NULL, 0));
    CHECK(vaPutImage(va, surface, image8.image_id, 0, 0, w, h, 0, 0, w, h) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(vaGetImage(va, surface, 0, 0, w, h, image8.image_id) == VA_STATUS_ERROR_INVALID_PARAMETER);

    unsigned char expected[samples * 2];
    for (unsigned i = 0; i < samples; ++i) {
        const unsigned value = (64 + i * 7 % 876) << 6;
        expected[2 * i] = value;
        expected[2 * i + 1] = value >> 8;
    }
    void *mapped;
    CHECK(image10.pitches[0] == w * 2 && image10.pitches[1] == w * 2 &&
          image10.offsets[1] == w * h * 2 && image10.data_size == sizeof(expected));
    VA(vaMapBuffer(va, image10.buf, &mapped));
    memcpy(mapped, expected, sizeof(expected));
    VA(vaUnmapBuffer(va, image10.buf));
    VA(vaPutImage(va, surface, image10.image_id, 0, 0, w, h, 0, 0, w, h));
    VA(vaMapBuffer(va, image10.buf, &mapped));
    memset(mapped, 0xff, image10.data_size);
    VA(vaUnmapBuffer(va, image10.buf));
    VA(vaGetImage(va, surface, 0, 0, w, h, image10.image_id));
    VA(vaMapBuffer(va, image10.buf, &mapped));
    CHECK(memcmp(mapped, expected, sizeof(expected)) == 0);
    VA(vaUnmapBuffer(va, image10.buf));
    const VARectangle region = {.x = 12, .y = 6, .width = 64, .height = 16};
    VAConfigAttrib format = {.type = VAConfigAttribRTFormat};
    VA(vaGetConfigAttributes(va, VAProfileNone, VAEntrypointVideoProc, &format, 1));
    CHECK((format.value & ~VA_RT_FORMAT_YUV420_12) == (VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10));
    format.value = VA_RT_FORMAT_YUV420_10;
    VAConfigID config;
    VA(vaCreateConfig(va, VAProfileNone, VAEntrypointVideoProc, &format, 1, &config));
    VAProfile profile;
    VAEntrypoint entrypoint;
    VAConfigAttrib attributes[16];
    int count = 0;
    CHECK(vaMaxNumConfigAttributes(va) <= 16);
    VA(vaQueryConfigAttributes(va, config, &profile, &entrypoint, attributes, &count));
    CHECK(count == 1 && attributes[0].type == VAConfigAttribRTFormat &&
          attributes[0].value == VA_RT_FORMAT_YUV420_10);

    VASurfaceAttrib supported[8];
    unsigned capacity = 8;
    VA(vaQuerySurfaceAttributes(va, config, supported, &capacity));
    unsigned pixel_formats = 0;
    for (unsigned i = 0; i < capacity; ++i) {
        if (supported[i].type == VASurfaceAttribPixelFormat) {
            CHECK(supported[i].value.value.i == VA_FOURCC_P010);
            ++pixel_formats;
        }
    }
    CHECK(pixel_formats == 1);

    VAContextID ctx;
    VASurfaceID output, nv12;
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420_10, region.width, region.height, &output, 1, NULL, 0));
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, region.width, region.height, &nv12, 1, NULL, 0));
    CHECK(vaCreateContext(va, config, region.width, region.height, 0, &nv12, 1, &ctx) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    VA(vaCreateContext(va, config, 0, 0, 0, NULL, 0, &ctx));
    VA(vaDestroyConfig(va, config));
    CHECK(vaBeginPicture(va, ctx, nv12) == VA_STATUS_ERROR_INVALID_SURFACE);
    queue(va, ctx, surface, output, &region, VA_ROTATION_NONE);

    VAImage cropped;
    VA(vaCreateImage(va, &f10, region.width, region.height, &cropped));
    VA(vaGetImage(va, output, 0, 0, region.width, region.height, cropped.image_id));
    VA(vaMapBuffer(va, cropped.buf, &mapped));
    for (unsigned y = 0; y < region.height; ++y)
        CHECK(memcmp((char *)mapped + cropped.pitches[0] * y,
                     expected + 2 * (w * (y + region.y) + region.x), 2 * region.width) == 0);
    for (unsigned y = 0; y < region.height / 2; ++y)
        CHECK(memcmp((char *)mapped + cropped.offsets[1] + cropped.pitches[1] * y,
                     expected + 2 * (w * (h + y + region.y / 2) + region.x), 2 * region.width) == 0);
    VA(vaUnmapBuffer(va, cropped.buf));
    VA(vaDestroyImage(va, cropped.image_id));

    VAProcPipelineParameterBuffer params = {.surface = nv12};
    VABufferID parameters;
    VA(vaCreateBuffer(va, ctx, VAProcPipelineParameterBufferType, sizeof(params), 1, &params,
                      &parameters));
    VA(vaBeginPicture(va, ctx, output));
    CHECK(vaRenderPicture(va, ctx, &parameters, 1) == VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);

    // The rejected render ends the picture without waiting for EndPicture.
    VA(vaBeginPicture(va, ctx, output));
    CHECK(vaRenderPicture(va, ctx, NULL, 0) == VA_STATUS_ERROR_INVALID_PARAMETER);
    VA(vaDestroyBuffer(va, parameters));

    // A later error discards the already accepted source as well.
    params.surface = surface;
    params.surface_region = &region;
    VA(vaCreateBuffer(va, ctx, VAProcPipelineParameterBufferType, sizeof(params), 1, &params,
                      &parameters));
    VA(vaBeginPicture(va, ctx, output));
    VA(vaRenderPicture(va, ctx, &parameters, 1));
    CHECK(vaRenderPicture(va, ctx, &parameters, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(vaEndPicture(va, ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);
    VA(vaDestroyBuffer(va, parameters));
    queue(va, ctx, surface, output, &region, VA_ROTATION_NONE);
    VA(vaSyncSurface(va, output));
    unsigned num_filters = 0;
    VAProcPipelineCaps caps;
    VA(vaQueryVideoProcFilters(va, ctx, NULL, &num_filters));
    VA(vaQueryVideoProcPipelineCaps(va, ctx, NULL, 0, &caps));
    VA(vaDestroyContext(va, ctx));
    VA(vaCreateConfig(va, VAProfileHEVCMain10, VAEntrypointVLD, NULL, 0, &config));
    VA(vaCreateContext(va, config, 320, 240, 0, NULL, 0, &ctx));
    CHECK(vaQueryVideoProcFilters(va, ctx, NULL, &num_filters) == VA_STATUS_ERROR_INVALID_CONTEXT);
    CHECK(vaQueryVideoProcPipelineCaps(va, ctx, NULL, 0, &caps) == VA_STATUS_ERROR_INVALID_CONTEXT);
    VA(vaDestroyContext(va, ctx));
    VA(vaDestroyConfig(va, config));
    VA(vaDestroySurfaces(va, &output, 1));
    VA(vaDestroySurfaces(va, &nv12, 1));
    VA(vaDestroySurfaces(va, &surface, 1));
    VA(vaDestroyImage(va, image8.image_id));
    VA(vaDestroyImage(va, image10.image_id));
}

static void check_nv12_padding(VADisplay va)
{
    enum { w = 64, h = 32, canvas_w = 96, canvas_h = 52 };
    VAImageFormat format = {.fourcc = VA_FOURCC_NV12};
    VAImage input, output;
    VASurfaceID source, target;
    VA(vaCreateImage(va, &format, w, h, &input));
    VA(vaCreateImage(va, &format, canvas_w, canvas_h, &output));
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, w, h, &source, 1, NULL, 0));
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, canvas_w, canvas_h, &target, 1, NULL, 0));
    void *mapped;
    VA(vaMapBuffer(va, input.buf, &mapped));
    memset(mapped, 91, input.data_size);
    VA(vaUnmapBuffer(va, input.buf));
    VA(vaPutImage(va, source, input.image_id, 0, 0, w, h, 0, 0, w, h));

    VAConfigID config;
    VAContextID ctx;
    VA(vaCreateConfig(va, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &config));
    VA(vaCreateContext(va, config, 0, 0, 0, NULL, 0, &ctx));
    VA(vaDestroyConfig(va, config));
    VARectangle inset = {.x = 14, .y = 8, .width = w, .height = h};
    VAProcPipelineParameterBuffer params = {
        .surface = source, .output_region = &inset, .output_background_color = 0xff000000,
    };
    const unsigned ranges[] = {VA_SOURCE_RANGE_REDUCED, VA_SOURCE_RANGE_FULL};
    for (unsigned i = 0; i < sizeof(ranges) / sizeof(ranges[0]); ++i) {
        VA(vaMapBuffer(va, output.buf, &mapped));
        memset(mapped, 109, output.data_size);
        VA(vaUnmapBuffer(va, output.buf));
        VA(vaPutImage(va, target, output.image_id, 0, 0, canvas_w, canvas_h, 0, 0, canvas_w, canvas_h));
        params.input_color_properties.color_range = params.output_color_properties.color_range = ranges[i];
        VABufferID buffer;
        VA(vaCreateBuffer(va, ctx, VAProcPipelineParameterBufferType, sizeof(params), 1, &params, &buffer));
        VA(vaBeginPicture(va, ctx, target));
        VA(vaRenderPicture(va, ctx, &buffer, 1));
        VA(vaDestroyBuffer(va, buffer));
        VA(vaEndPicture(va, ctx));
        VA(vaGetImage(va, target, 0, 0, canvas_w, canvas_h, output.image_id));
        VA(vaMapBuffer(va, output.buf, &mapped));
        for (unsigned p = 0; p < 2; ++p) {
            const unsigned char *bytes = (unsigned char *)mapped + output.offsets[p];
            const unsigned top = (unsigned)inset.y >> p;
            const unsigned bottom = top + (h >> p);
            const unsigned left = inset.x;
            const unsigned right = left + w;
            const unsigned black = p ? 128 : ranges[i] == VA_SOURCE_RANGE_FULL ? 0 : 16;
            for (unsigned y = 0; y < (canvas_h >> p); ++y)
                for (unsigned x = 0; x < canvas_w; ++x)
                    CHECK(bytes[y * output.pitches[p] + x] ==
                          (y >= top && y < bottom && x >= left && x < right ? 91 : black));
        }
        VA(vaUnmapBuffer(va, output.buf));
    }
    for (unsigned i = 0; i < 2; ++i) {
        inset.x = i ? 14 : 15;
        params.output_background_color = i ? 0 : 0xff000000;
        VABufferID buffer;
        VA(vaCreateBuffer(va, ctx, VAProcPipelineParameterBufferType, sizeof(params), 1, &params, &buffer));
        VA(vaBeginPicture(va, ctx, target));
        CHECK(vaRenderPicture(va, ctx, &buffer, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
        VA(vaDestroyBuffer(va, buffer));
    }
    // Sharing the destination after RenderPicture must still prevent queueing.
    params.output_background_color = 0xff000000;
    VABufferID buffer;
    VA(vaCreateBuffer(va, ctx, VAProcPipelineParameterBufferType, sizeof(params), 1, &params, &buffer));
    VA(vaBeginPicture(va, ctx, target));
    VA(vaRenderPicture(va, ctx, &buffer, 1));
    VA(vaDestroyBuffer(va, buffer));
    VADRMPRIMESurfaceDescriptor descriptor;
    VA(vaExportSurfaceHandle(va, target, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                             VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &descriptor));
    for (unsigned i = 0; i < descriptor.num_objects; ++i)
        close(descriptor.objects[i].fd);
    CHECK(vaEndPicture(va, ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);

    VA(vaDestroyContext(va, ctx));
    VA(vaDestroySurfaces(va, &source, 1));
    VA(vaDestroySurfaces(va, &target, 1));
    VA(vaDestroyImage(va, input.image_id));
    VA(vaDestroyImage(va, output.image_id));
    puts("NV12 padding overwrote every visible border sample in both ranges");
}

static void check_allocation_retry(VADisplay va)
{
    void (*fail_allocations)(int) = dlsym(RTLD_DEFAULT, "tegra_observe_fail_allocations");
    CHECK(fail_allocations != NULL);

    enum { width = 64, height = 32 };
    VAImageFormat format = {.fourcc = VA_FOURCC_NV12};
    VAImage image;
    VASurfaceID surfaces[2];
    VAConfigID config;
    VAContextID ctx;
    VA(vaCreateImage(va, &format, width, height, &image));
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, width, height, surfaces, 2, NULL, 0));
    VA(vaCreateConfig(va, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &config));
    VA(vaCreateContext(va, config, 0, 0, 0, NULL, 0, &ctx));
    VA(vaDestroyConfig(va, config));

    void *pixels;
    VA(vaMapBuffer(va, image.buf, &pixels));
    memset(pixels, 91, image.data_size);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaPutImage(va, surfaces[0], image.image_id, 0, 0, width, height, 0, 0, width, height));

    fail_allocations(1);
    queue(va, ctx, surfaces[0], surfaces[1], NULL, VA_ROTATION_NONE);
    CHECK(vaSyncSurface(va, surfaces[1]) == VA_STATUS_ERROR_ALLOCATION_FAILED);
    CHECK(vaGetImage(va, surfaces[1], 0, 0, width, height, image.image_id) == VA_STATUS_ERROR_ALLOCATION_FAILED);
    fail_allocations(0);

    queue(va, ctx, surfaces[0], surfaces[1], NULL, VA_ROTATION_NONE);
    VA(vaSyncSurface(va, surfaces[1]));
    VA(vaMapBuffer(va, image.buf, &pixels));
    memset(pixels, 0, image.data_size);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaGetImage(va, surfaces[1], 0, 0, width, height, image.image_id));
    VA(vaMapBuffer(va, image.buf, &pixels));
    for (unsigned i = 0; i < image.data_size; ++i)
        CHECK(((const unsigned char *)pixels)[i] == 91);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaDestroyContext(va, ctx));
    VA(vaDestroySurfaces(va, surfaces, 2));
    VA(vaDestroyImage(va, image.image_id));
    puts("Retried the same VA context and destination after allocation failure with exact NV12 output");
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
    if (argc > 2) {
        CHECK(argc == 3 && strcmp(argv[2], "--allocation-retry") == 0);
        check_allocation_retry(va);
        VA(vaTerminate(va));
        close(fd);
        return 0;
    }
    const int profile_capacity = vaMaxNumProfiles(va);
    CHECK(profile_capacity >= 1 && profile_capacity <= 32);
    VAProfile profiles[32];
    int count = 0;
    VA(vaQueryConfigProfiles(va, profiles, &count));
    CHECK(count > 0 && count <= profile_capacity);
    const VAProfile required[] = {VAProfileH264ConstrainedBaseline, VAProfileH264Main,
                                  VAProfileH264High, VAProfileHEVCMain, VAProfileHEVCMain10};
    for (unsigned i = 0; i < sizeof(required) / sizeof(required[0]); ++i) {
        int found = 0;
        for (int index = 0; index < count; ++index)
            found |= profiles[index] == required[i];
        CHECK(found);
        VAEntrypoint entries[2];
        int entry_count = 0;
        CHECK(vaMaxNumEntrypoints(va) <= 2);
        VA(vaQueryConfigEntrypoints(va, required[i], entries, &entry_count));
        CHECK(entry_count >= 1 && entry_count <= 2 && entries[0] == VAEntrypointVLD);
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
    queue(va, first, surfaces[0], surfaces[1], NULL, VA_ROTATION_NONE);
    queue(va, second, surfaces[1], surfaces[2], NULL, VA_ROTATION_NONE);

    const VARectangle region = {.x = 8, .y = 6, .width = 32, .height = 16};
    VASurfaceID cropped, rotated;
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, region.width, region.height, &cropped, 1, NULL, 0));
    VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, region.height, region.width, &rotated, 1, NULL, 0));
    queue(va, second, surfaces[2], cropped, &region, VA_ROTATION_NONE);
    queue(va, second, surfaces[2], rotated, &region, VA_ROTATION_90);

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
    for (unsigned i = 0; i < image.data_size; ++i)
        CHECK(((unsigned char *)pixels)[i] == 0);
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

    VA(vaCreateImage(va, &format, region.height, region.width, &image));
    VA(vaGetImage(va, rotated, 0, 0, region.height, region.width, image.image_id));
    VA(vaMapBuffer(va, image.buf, &pixels));
    for (unsigned plane = 0; plane < 2; ++plane)
        for (unsigned y = 0; y < ((unsigned)region.width >> plane); ++y)
            for (unsigned x = 0; x < ((unsigned)region.height >> plane); ++x) {
                const unsigned source_row = ((region.y + region.height) >> plane) - 1 - x;
                const unsigned source_column = region.x + (y << plane);
                const unsigned source = plane * 64 * 32 + source_row * 64 + source_column;
                const unsigned target = image.offsets[plane] + y * image.pitches[plane] + (x << plane);
                CHECK(memcmp((char *)pixels + target, expected + source, 1U << plane) == 0);
            }
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaDestroyImage(va, image.image_id));
    VA(vaDestroySurfaces(va, &rotated, 1));
    check_p010(va);
    check_nv12_padding(va);
    VA(vaTerminate(va));
    close(fd);
    puts("Verified queued NV12 dependency, early ID retirement, capability bounds, exact NV12 and P010 transfers, crops and cropped rotation");
    return 0;
}
