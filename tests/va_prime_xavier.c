// The PRIME2 buffers are deliberately offset inside larger linear objects.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <time.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define VA(x) do { VAStatus s_ = (x); if (s_ != VA_STATUS_SUCCESS) { \
    fprintf(stderr, "%s: %s\n", #x, vaErrorStr(s_)); exit(1); } } while (0)

enum { width = 320, height = 240 };

#include "va_prime_fixture.h"

static uint16_t sample(unsigned x, unsigned y, unsigned plane, unsigned depth)
{
    uint16_t base = (plane ? 96 : 32) + ((x * 7 + y * 13) % 96);
    if (depth == 8)
        return base;
    const unsigned factor = 1U << (depth - 8);
    return (base * factor + (x + y) % factor) << (16 - depth);
}

static void pixels_rect(unsigned char *base, unsigned pitch, unsigned plane, unsigned depth,
                        unsigned w, unsigned h, int write_pixels)
{
    for (unsigned y = 0; y < (h >> plane); ++y)
        for (unsigned x = 0; x < w; ++x) {
            const uint16_t expected = sample(x, y, plane, depth);
            unsigned char *p = base + y * pitch + x * (depth == 8 ? 1 : 2);
            if (write_pixels) {
                *p = expected & 255;
                if (depth != 8)
                    p[1] = expected >> 8;
            } else {
                CHECK(*p == (expected & 255));
                if (depth != 8)
                    CHECK(p[1] == expected >> 8);
            }
        }
}

static void pixels(unsigned char *base, unsigned pitch, unsigned plane, unsigned depth, int write_pixels)
{
    pixels_rect(base, pitch, plane, depth, width, height, write_pixels);
}

static void check_tiled(const unsigned char *base, unsigned pitch, unsigned plane, unsigned depth, unsigned bh)
{
    const unsigned bytes = depth == 8 ? 1 : 2;
    for (unsigned y = 0; y < ((unsigned)height >> plane); ++y)
        for (unsigned x = 0; x < width; ++x) {
            const uint16_t expected = sample(x, y, plane, depth);
            const unsigned char *p = base + prime_fixture_tiled_byte(x * bytes, y, pitch, bh);
            if (p[0] != (expected & 255) || (depth != 8 && p[1] != expected >> 8)) {
                fprintf(stderr, "Unexpected tiled sample at plane %u (%u,%u), got %u, expected %u\n",
                        plane, x, y, depth == 8 ? p[0] : p[0] | p[1] << 8, expected);
                exit(1);
            }
        }
}

static void cpu_sync(int fd, uint64_t flags)
{
    struct dma_buf_sync sync = {.flags = flags};
    CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
}

static void check_blank_image(VADisplay va, VASurfaceID surface, const VAImage *image, unsigned bytes)
{
    VA(vaGetImage(va, surface, 0, 0, width, height, image->image_id));
    void *mapped;
    VA(vaMapBuffer(va, image->buf, &mapped));
    const unsigned char *data = mapped;
    for (unsigned plane = 0; plane < 2; ++plane)
        for (unsigned y = 0; y < ((unsigned)height >> plane); ++y)
            for (unsigned x = 0; x < width * bytes; ++x)
                CHECK(data[image->offsets[plane] + y * image->pitches[plane] + x] == 0);
    VA(vaUnmapBuffer(va, image->buf));
}

static void test_linear_padding(VADisplay va, unsigned format, unsigned depth, int vpp)
{
    enum { w = 318, h = 242, backed_rows = 248 };
    CHECK(depth == 10 || depth == 12);
    VASurfaceID original, imported;
    VA(vaCreateSurfaces(va, format, w, h, &original, 1, NULL, 0));
    VAImageFormat image_format = {.fourcc = depth == 10 ? VA_FOURCC_P010 : VA_FOURCC_P012};
    VAImage image;
    VA(vaCreateImage(va, &image_format, w, h, &image));
    CHECK(image.width == w && image.height == h && image.num_planes == 2);
    void *data;
    CHECK(vaDestroyBuffer(va, image.buf) == VA_STATUS_ERROR_INVALID_BUFFER);
    VA(vaMapBuffer(va, image.buf, &data));
    CHECK(vaDestroyImage(va, image.image_id) == VA_STATUS_ERROR_SURFACE_BUSY);
    for (unsigned plane = 0; plane < 2; ++plane)
        pixels_rect((unsigned char *)data + image.offsets[plane], image.pitches[plane], plane, depth, w, h, 1);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaPutImage(va, original, image.image_id, 0, 0, w, h, 0, 0, w, h));

    VADRMPRIMESurfaceDescriptor desc;
    VA(vaExportSurfaceHandle(va, original, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                             VA_EXPORT_SURFACE_COMPOSED_LAYERS | VA_EXPORT_SURFACE_READ_WRITE, &desc));
    CHECK(desc.width == w && desc.height == h && desc.fourcc == image_format.fourcc);
    CHECK(desc.num_objects == 1 && desc.num_layers == 1 && desc.layers[0].num_planes == 2);
    CHECK(desc.objects[0].drm_format_modifier == DRM_FORMAT_MOD_LINEAR);
    const unsigned pitch = desc.layers[0].pitch[0];
    CHECK(pitch == 768 && desc.layers[0].pitch[1] == pitch);
    CHECK(desc.layers[0].offset[0] == 0 && desc.layers[0].offset[1] == pitch * backed_rows);
    const size_t size = desc.objects[0].size;
    CHECK(size >= pitch * (backed_rows + backed_rows / 2));
    VA(vaDestroySurfaces(va, &original, 1));

    const int fd = desc.objects[0].fd;
    unsigned char *map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    cpu_sync(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    for (unsigned plane = 0; plane < 2; ++plane)
        pixels_rect(map + desc.layers[0].offset[plane], pitch, plane, depth, w, h, 0);
    cpu_sync(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    CHECK(munmap(map, size) == 0);

    VA(prime_fixture_import(va, format, &desc, &imported));
    CHECK(close(fd) == 0);
    VA(vaMapBuffer(va, image.buf, &data));
    memset(data, 0, image.data_size);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaGetImage(va, imported, 0, 0, w, h, image.image_id));
    VA(vaMapBuffer(va, image.buf, &data));
    for (unsigned plane = 0; plane < 2; ++plane)
        pixels_rect((unsigned char *)data + image.offsets[plane], image.pitches[plane], plane, depth, w, h, 0);
    VA(vaUnmapBuffer(va, image.buf));
    if (vpp) {
        VADRMPRIMESurfaceDescriptor target = prime_fixture_split(va, format, w, h);
        const unsigned char sentinel = 0xa5;
        for (unsigned plane = 0; plane < 2; ++plane) {
            const size_t size = target.objects[plane].size;
            const int fd = target.objects[plane].fd;
            unsigned char *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            CHECK(map != MAP_FAILED);
            cpu_sync(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
            memset(map, sentinel, size);
            cpu_sync(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
            CHECK(munmap(map, size) == 0);
        }
        VASurfaceID dest;
        VA(prime_fixture_import(va, format, &target, &dest));
        VAConfigID config;
        VAContextID context;
        VA(vaCreateConfig(va, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &config));
        VA(vaCreateContext(va, config, w, h, VA_PROGRESSIVE, &dest, 1, &context));
        VAProcPipelineParameterBuffer params = {.surface = imported};
        VABufferID job;
        VA(vaCreateBuffer(va, context, VAProcPipelineParameterBufferType, sizeof(params), 1, &params, &job));
        VA(vaBeginPicture(va, context, dest));
        VA(vaRenderPicture(va, context, &job, 1));
        VA(vaEndPicture(va, context));
        VA(vaSyncSurface(va, dest));
        VA(vaDestroyBuffer(va, job));
        VA(vaDestroyContext(va, context));
        VA(vaDestroyConfig(va, config));
        VA(vaDestroySurfaces(va, &dest, 1));
        for (unsigned plane = 0; plane < 2; ++plane) {
            const size_t plane_size = target.objects[plane].size;
            const int plane_fd = target.objects[plane].fd;
            unsigned char *plane_map = mmap(NULL, plane_size, PROT_READ, MAP_SHARED, plane_fd, 0);
            CHECK(plane_map != MAP_FAILED);
            cpu_sync(plane_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
            const unsigned offset = target.layers[0].offset[plane];
            const unsigned stride = target.layers[0].pitch[plane];
            pixels_rect(plane_map + offset, stride, plane, depth, w, h, 0);
            for (size_t byte = 0; byte < plane_size; ++byte) {
                if (byte < offset || (byte - offset) / stride >= ((unsigned)h >> plane) ||
                    (byte - offset) % stride >= 2 * w)
                    CHECK(plane_map[byte] == sentinel);
            }
            cpu_sync(plane_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
            CHECK(munmap(plane_map, plane_size) == 0);
            CHECK(close(plane_fd) == 0);
        }
        puts("VIC re-import to split PRIME2 preserved visible pixels and caller padding.");
    }
    VA(vaDestroyImage(va, image.image_id));
    CHECK(vaMapBuffer(va, image.buf, &data) == VA_STATUS_ERROR_INVALID_BUFFER);
    CHECK(vaDestroyImage(va, image.image_id) == VA_STATUS_ERROR_INVALID_IMAGE);
    VA(vaDestroySurfaces(va, &imported, 1));
    VA(vaTerminate(va));
    printf("%s visible %ux%u, backing %u rows, exact PRIME2 and VA image samples.\n",
           depth == 10 ? "P010" : "P012", w, h, backed_rows);
}

static void test_allocated(VADisplay va, unsigned format, unsigned depth)
{
    uint64_t modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 0, 0xfe, 4);
    VADRMFormatModifierList mods[] = {{1, &modifier}, {1, &modifier}, {1, &modifier}};
    VASurfaceAttrib request = {VASurfaceAttribDRMFormatModifiers, VA_SURFACE_ATTRIB_SETTABLE,
        {.type = VAGenericValueTypePointer, .value.p = mods}};
    VASurfaceID surfaces[3];
    VA(vaCreateSurfaces(va, format, width, height, surfaces, 3, &request, 1));

    const unsigned bytes = depth == 8 ? 1 : 2;
    VAImageFormat image_format = {.fourcc = depth == 8 ? VA_FOURCC_NV12 :
        depth == 10 ? VA_FOURCC_P010 : VA_FOURCC_P012};
    VAImage image;
    VA(vaCreateImage(va, &image_format, width, height, &image));
    check_blank_image(va, surfaces[0], &image, bytes);

    VADRMPRIMESurfaceDescriptor initial;
    VA(vaExportSurfaceHandle(va, surfaces[0], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                            VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &initial));
    CHECK(initial.num_objects == 1 && initial.num_layers == 1);
    CHECK(initial.objects[0].drm_format_modifier == modifier);
    CHECK(initial.layers[0].pitch[0] >= width * bytes && initial.layers[0].pitch[1] == initial.layers[0].pitch[0]);
    CHECK(initial.layers[0].offset[1] >= initial.layers[0].pitch[0] * height);

    VAConfigID cfg;
    VAContextID vpp;
    VA(vaCreateConfig(va, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &cfg));
    VA(vaCreateContext(va, cfg, width, height, VA_PROGRESSIVE, surfaces + 2, 1, &vpp));
    VAProcPipelineParameterBuffer params = {.surface = surfaces[1]};
    VABufferID job;
    VA(vaCreateBuffer(va, vpp, VAProcPipelineParameterBufferType, sizeof(params), 1, &params, &job));
    VA(vaBeginPicture(va, vpp, surfaces[2]));
    VA(vaRenderPicture(va, vpp, &job, 1));
    VA(vaEndPicture(va, vpp));
    check_blank_image(va, surfaces[2], &image, bytes);
    VA(vaDestroyBuffer(va, job));
    VA(vaDestroyContext(va, vpp));
    VA(vaDestroyConfig(va, cfg));

    void *data;
    VA(vaMapBuffer(va, image.buf, &data));
    for (unsigned plane = 0; plane < 2; ++plane)
        pixels((unsigned char *)data + image.offsets[plane], image.pitches[plane], plane, depth, 1);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaPutImage(va, surfaces[0], image.image_id, 0, 0, width, height, 0, 0, width, height));
    VA(vaGetImage(va, surfaces[0], 0, 0, width, height, image.image_id));
    VA(vaMapBuffer(va, image.buf, &data));
    for (unsigned plane = 0; plane < 2; ++plane)
        pixels((unsigned char *)data + image.offsets[plane], image.pitches[plane], plane, depth, 0);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaDestroyImage(va, image.image_id));
    VA(vaDestroySurfaces(va, surfaces, 3));
    VA(vaTerminate(va));

    const int exported = initial.objects[0].fd;
    const size_t size = initial.objects[0].size;
    const unsigned char *map = mmap(NULL, size, PROT_READ, MAP_SHARED, exported, 0);
    CHECK(map != MAP_FAILED);
    cpu_sync(exported, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    for (size_t offset = 0; offset < size; ++offset)
        CHECK(map[offset] == 0);
    cpu_sync(exported, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    CHECK(munmap((void *)map, size) == 0);
    close(exported);
    printf("%u-bit native blank read, export, VPP and upload preserve pixels.\n", depth);
}

static void check_alias_copy(VADisplay va, VASurfaceID source, VASurfaceID dest, VAImage *image, unsigned depth)
{
    VAConfigID cfg;
    VAContextID vpp;
    VA(vaCreateConfig(va, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &cfg));
    VA(vaCreateContext(va, cfg, width, height, VA_PROGRESSIVE, &dest, 1, &vpp));
    VAProcPipelineParameterBuffer params = {.surface = source};
    VABufferID job;
    VA(vaCreateBuffer(va, vpp, VAProcPipelineParameterBufferType, sizeof(params), 1, &params, &job));
    VA(vaBeginPicture(va, vpp, dest));
    VA(vaRenderPicture(va, vpp, &job, 1));
    VA(vaEndPicture(va, vpp));

    void *map;
    VA(vaGetImage(va, dest, 0, 0, width, height, image->image_id));
    VA(vaMapBuffer(va, image->buf, &map));
    for (unsigned plane = 0; plane < 2; ++plane)
        pixels((unsigned char *)map + image->offsets[plane], image->pitches[plane], plane, depth, 0);
    VA(vaUnmapBuffer(va, image->buf));
    VA(vaDestroyBuffer(va, job));
    VA(vaDestroyContext(va, vpp));
    VA(vaDestroyConfig(va, cfg));
}

static void test_display_alias(VADisplay first, int fd, const char *node, unsigned format, unsigned depth,
                               int independent)
{
    const int peer = independent ? open(node, O_RDWR | O_CLOEXEC) : fcntl(fd, F_DUPFD_CLOEXEC, 0);
    CHECK(peer >= 0);
    VADisplay second = vaGetDisplayDRM(peer);
    int major, minor;
    VA(vaInitialize(second, &major, &minor));

    VADRMPRIMESurfaceDescriptor descriptor = prime_fixture_object(first, format, width, height);
    VASurfaceID first_source, source, dest;
    VA(prime_fixture_import(first, format, &descriptor, &first_source));
    VA(prime_fixture_import(second, format, &descriptor, &source));
    close(descriptor.objects[0].fd);
    VA(vaCreateSurfaces(second, format, width, height, &dest, 1, NULL, 0));

    VAImageFormat image_format = {.fourcc = descriptor.fourcc};
    VAImage image;
    VA(vaCreateImage(second, &image_format, width, height, &image));
    void *map;
    VA(vaMapBuffer(second, image.buf, &map));
    for (unsigned plane = 0; plane < 2; ++plane)
        pixels((unsigned char *)map + image.offsets[plane], image.pitches[plane], plane, depth, 1);
    VA(vaUnmapBuffer(second, image.buf));
    VA(vaPutImage(second, source, image.image_id, 0, 0, width, height, 0, 0, width, height));

    VA(vaDestroySurfaces(first, &first_source, 1));
    VA(vaTerminate(first));

    check_alias_copy(second, source, dest, &image, depth);
    VA(vaDestroyImage(second, image.image_id));
    VA(vaDestroySurfaces(second, &source, 1));
    VA(vaDestroySurfaces(second, &dest, 1));
    VA(vaTerminate(second));
    close(peer);
    printf("%u-bit import stays usable on a %s DRM descriptor after the first VA display closes.\n",
           depth, independent ? "separately opened" : "duplicated");
}

enum { alias_rounds = 120 };

struct alias_race {
    pthread_barrier_t phase;
    VADisplay peer;
    unsigned format;
    VADRMPRIMESurfaceDescriptor descriptor;
    VASurfaceID source;
};

static void alias_rendezvous(struct alias_race *race)
{
    const int status = pthread_barrier_wait(&race->phase);
    CHECK(status == 0 || status == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *race_alias_import(void *data)
{
    struct alias_race *race = data;
    for (unsigned i = 0; i < alias_rounds; ++i) {
        alias_rendezvous(race);
        VA(prime_fixture_import(race->peer, race->format, &race->descriptor, &race->source));
        alias_rendezvous(race);
    }
    return NULL;
}

static void test_display_alias_race(VADisplay first, int fd, const char *node, unsigned format,
                                    unsigned depth, int independent)
{
    const int peer_fd = independent ? open(node, O_RDWR | O_CLOEXEC) : fcntl(fd, F_DUPFD_CLOEXEC, 0);
    CHECK(peer_fd >= 0);
    VADisplay second = vaGetDisplayDRM(peer_fd);
    int major, minor;
    VA(vaInitialize(second, &major, &minor));

    VADRMPRIMESurfaceDescriptor descriptor = prime_fixture_object(first, format, width, height);
    VAImageFormat image_format = {.fourcc = descriptor.fourcc};
    VAImage first_image, second_image;
    VA(vaCreateImage(first, &image_format, width, height, &first_image));
    VA(vaCreateImage(second, &image_format, width, height, &second_image));
    void *map;
    VA(vaMapBuffer(first, first_image.buf, &map));
    for (unsigned plane = 0; plane < 2; ++plane)
        pixels((unsigned char *)map + first_image.offsets[plane], first_image.pitches[plane], plane, depth, 1);
    VA(vaUnmapBuffer(first, first_image.buf));

    struct alias_race race = {.peer = second, .format = format, .descriptor = descriptor};
    pthread_t importer;
    CHECK(pthread_barrier_init(&race.phase, NULL, 2) == 0);
    CHECK(pthread_create(&importer, NULL, race_alias_import, &race) == 0);
    for (unsigned i = 0; i < alias_rounds; ++i) {
        VASurfaceID first_source;
        VA(prime_fixture_import(first, format, &descriptor, &first_source));
        if (i == 0) {
            VA(vaPutImage(first, first_source, first_image.image_id, 0, 0, width, height, 0, 0, width, height));
            VA(vaDestroyImage(first, first_image.image_id));
        }
        // Exercise both ordered handoffs as well as simultaneous release
        // and import. In the final race release the entire first display.
        const int final = i + 1 == alias_rounds;
        if (i % 3 == 0)
            VA(vaDestroySurfaces(first, &first_source, 1));
        alias_rendezvous(&race);
        if (final)
            VA(vaTerminate(first));
        else if (i % 3 == 1)
            VA(vaDestroySurfaces(first, &first_source, 1));
        alias_rendezvous(&race);
        if (!final && i % 3 == 2)
            VA(vaDestroySurfaces(first, &first_source, 1));

        VA(vaGetImage(second, race.source, 0, 0, width, height, second_image.image_id));
        VA(vaMapBuffer(second, second_image.buf, &map));
        for (unsigned plane = 0; plane < 2; ++plane)
            pixels((unsigned char *)map + second_image.offsets[plane], second_image.pitches[plane], plane, depth, 0);
        VA(vaUnmapBuffer(second, second_image.buf));
        if (i + 1 < alias_rounds)
            VA(vaDestroySurfaces(second, &race.source, 1));
    }
    CHECK(pthread_join(importer, NULL) == 0);
    CHECK(pthread_barrier_destroy(&race.phase) == 0);
    close(descriptor.objects[0].fd);

    VASurfaceID dest;
    VA(vaCreateSurfaces(second, format, width, height, &dest, 1, NULL, 0));
    check_alias_copy(second, race.source, dest, &second_image, depth);
    VA(vaDestroyImage(second, second_image.image_id));
    VA(vaDestroySurfaces(second, &race.source, 1));
    VA(vaDestroySurfaces(second, &dest, 1));
    VA(vaTerminate(second));
    close(peer_fd);
    printf("%u-bit pixels survived %u concurrent reimports on %s DRM files, display teardown and VIC copy.\n",
           depth, alias_rounds, independent ? "separate" : "shared");
}

static int wait_for_submit_poll(int (*poll_submit)(void))
{
    struct timespec start, now;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    const time_t deadline = start.tv_sec + 2;
    int result;
    do {
        result = poll_submit();
        if (result != -EAGAIN)
            return result;
        sched_yield();
        CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    } while (now.tv_sec < deadline || (now.tv_sec == deadline && now.tv_nsec < start.tv_nsec));
    return result;
}

static void test_queued_copy(const char *node, int poll_then_wait)
{
    void (*arm)(void) = dlsym(RTLD_DEFAULT, "tegra_observe_arm_submit_poll");
    int (*poll_submit)(void) = dlsym(RTLD_DEFAULT, "tegra_observe_poll_submit");
    CHECK(poll_then_wait || (arm && poll_submit));
    enum { w = 1920, h = 1080 };
    unsigned pending_after_destroy = 0, timed_out_polls = 0;
    for (unsigned round = 0; round < 8; ++round) {
        const int render = open(node, O_RDWR | O_CLOEXEC);
        CHECK(render >= 0);
        VADisplay va = vaGetDisplayDRM(render);
        int major, minor;
        VA(vaInitialize(va, &major, &minor));
        VASurfaceID surfaces[2];
        VA(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, w, h, surfaces, 2, NULL, 0));

        VAImageFormat format = {.fourcc = VA_FOURCC_NV12};
        VAImage image;
        VA(vaCreateImage(va, &format, w, h, &image));
        void *data = NULL;
        VA(vaMapBuffer(va, image.buf, &data));
        for (unsigned plane = 0; plane < 2; ++plane)
            pixels_rect((unsigned char *)data + image.offsets[plane], image.pitches[plane], plane, 8, w, h, 1);
        VA(vaUnmapBuffer(va, image.buf));
        VA(vaPutImage(va, surfaces[0], image.image_id, 0, 0, w, h, 0, 0, w, h));
        VA(vaDestroyImage(va, image.image_id));

        VADRMPRIMESurfaceDescriptor target;
        VA(vaExportSurfaceHandle(va, surfaces[1], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                VA_EXPORT_SURFACE_COMPOSED_LAYERS | VA_EXPORT_SURFACE_READ_WRITE, &target));
        CHECK(target.num_objects == 1 && target.num_layers == 1 && target.layers[0].num_planes == 2);
        const int dma_buf = target.objects[0].fd;
        struct stat target_stat;
        CHECK(fstat(dma_buf, &target_stat) == 0);
        CHECK(target_stat.st_ino > 0 && target_stat.st_size > 0);

        VAConfigID config;
        VAContextID context;
        VA(vaCreateConfig(va, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &config));
        VA(vaCreateContext(va, config, w, h, VA_PROGRESSIVE, &surfaces[1], 1, &context));
        VAProcPipelineParameterBuffer params = {.surface = surfaces[0]};
        VABufferID job;
        VA(vaCreateBuffer(va, context, VAProcPipelineParameterBufferType, sizeof(params), 1, &params, &job));
        VA(vaBeginPicture(va, context, surfaces[1]));
        VA(vaRenderPicture(va, context, &job, 1));
        if (!poll_then_wait)
            arm();
        VA(vaEndPicture(va, context));
        int before = 0, after = 0;
        if (poll_then_wait) {
            const VAStatus status = vaSyncSurface2(va, surfaces[1], 0);
            CHECK(status == VA_STATUS_SUCCESS || status == VA_STATUS_ERROR_TIMEDOUT);
            timed_out_polls += status == VA_STATUS_ERROR_TIMEDOUT;
            VA(vaSyncSurface2(va, surfaces[1], VA_TIMEOUT_INFINITE));
            VA(vaSyncSurface2(va, surfaces[1], 0));
        } else {
            before = wait_for_submit_poll(poll_submit);
            CHECK(before >= 0);
        }
        VA(vaDestroyBuffer(va, job));
        VA(vaDestroyContext(va, context));
        VA(vaDestroySurfaces(va, surfaces, 2));
        if (!poll_then_wait) {
            after = poll_submit();
            CHECK(after >= 0 && (!after || before));
            pending_after_destroy += after == 1;
        }
        VA(vaDestroyConfig(va, config));
        VA(vaTerminate(va));
        CHECK(close(render) == 0);

        const size_t size = target.objects[0].size;
        unsigned char *map = mmap(NULL, size, PROT_READ, MAP_SHARED, dma_buf, 0);
        CHECK(map != MAP_FAILED);
        cpu_sync(dma_buf, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        for (unsigned plane = 0; plane < 2; ++plane)
            pixels_rect(map + target.layers[0].offset[plane], target.layers[0].pitch[plane], plane, 8, w, h, 0);
        cpu_sync(dma_buf, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
        CHECK(munmap(map, size) == 0);
        CHECK(close(dma_buf) == 0);
        if (!poll_then_wait)
            printf("round %u: pending before teardown %d, after removing VA IDs %d, "
                   "destination inode=%ju bytes=%ju\n", round + 1, before, after,
                   (uintmax_t)target_stat.st_ino, (uintmax_t)target_stat.st_size);
    }
    if (poll_then_wait) {
        printf("%u/8 nonblocking polls timed out. All eight waits, repeat polls and exports matched.\n",
               timed_out_polls);
        CHECK(timed_out_polls != 0);
    } else {
        printf("%u/8 submissions remained pending after VA IDs were removed. All exports matched.\n",
               pending_after_destroy);
        CHECK(pending_after_destroy != 0);
    }
}

int main(int argc, char **argv)
{
    if (argc == 3 && (!strcmp(argv[2], "--cancel-copy") || !strcmp(argv[2], "--poll-copy"))) {
        test_queued_copy(argv[1], !strcmp(argv[2], "--poll-copy"));
        return 0;
    }
    const int allocated = argc == 4 && !strcmp(argv[3], "--allocated");
    const int linear_padding_vpp = argc == 4 && !strcmp(argv[3], "--linear-padding-vpp");
    const int linear_padding = linear_padding_vpp || (argc == 4 && !strcmp(argv[3], "--linear-padding"));
    const int race_shared = argc == 4 && !strcmp(argv[3], "--race-shared-file");
    const int race_separate = argc == 4 && !strcmp(argv[3], "--race-separate-file");
    const int shared_file = argc == 4 && !strcmp(argv[3], "--shared-file");
    const int separate_file = argc == 4 && !strcmp(argv[3], "--separate-file");
    const int split = argc == 4 && !strcmp(argv[3], "--split");
    const int seed_tiled = argc >= 4 && !strcmp(argv[3], "--tiled-seeded");
    const int tiled = seed_tiled || (argc >= 4 && !strcmp(argv[3], "--tiled"));
    const unsigned block_height = argc == 5 ? strtoul(argv[4], NULL, 10) : 2;
    CHECK(argc <= 5 && (argc != 5 || tiled));
    CHECK(argc == 3 || allocated || linear_padding || split || tiled || shared_file || separate_file || race_shared || race_separate);
    const unsigned depth = strtoul(argv[2], NULL, 10);
    CHECK(depth == 8 || depth == 10 || depth == 12);
    const unsigned format = depth == 8 ? VA_RT_FORMAT_YUV420
        : depth == 10 ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420_12;
    int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    VADisplay va = vaGetDisplayDRM(fd);
    int major, minor;
    VA(vaInitialize(va, &major, &minor));
    if (linear_padding) {
        test_linear_padding(va, format, depth, linear_padding_vpp);
        close(fd);
        return 0;
    }
    if (race_shared || race_separate) {
        test_display_alias_race(va, fd, argv[1], format, depth, race_separate);
        close(fd);
        return 0;
    }
    if (shared_file || separate_file) {
        test_display_alias(va, fd, argv[1], format, depth, separate_file);
        close(fd);
        return 0;
    }
    if (allocated) {
        test_allocated(va, format, depth);
        close(fd);
        return 0;
    }
    VADRMPRIMESurfaceDescriptor in = split ? prime_fixture_split(va, format, width, height)
                                         : prime_fixture_object(va, format, width, height);
    VADRMPRIMESurfaceDescriptor out = split ? prime_fixture_split(va, format, width, height)
                                          : prime_fixture_object(va, format, width, height);
    if (tiled) {
        close(in.objects[0].fd);
        close(out.objects[0].fd);
        in = prime_fixture_tiled_layout(va, format, width, height, block_height);
        out = prime_fixture_tiled_layout(va, format, width, height, block_height);
    }
    CHECK((in.objects[0].drm_format_modifier != DRM_FORMAT_MOD_LINEAR) == tiled);
    int in_fd = in.objects[0].fd, out_fd = out.objects[0].fd;
    VASurfaceID source, dest, unused;

    VADRMPRIMESurfaceDescriptor bad = in;
    bad.objects[0].size++;
    CHECK(prime_fixture_import(va, format, &bad, &unused) == VA_STATUS_ERROR_INVALID_PARAMETER);
    bad = in;
    if (split) {
        bad.objects[1].fd = bad.objects[0].fd;
        CHECK(prime_fixture_import(va, format, &bad, &unused) == VA_STATUS_ERROR_INVALID_PARAMETER);
        bad = in;
        bad.objects[1].size = bad.layers[0].offset[1];
        CHECK(prime_fixture_import(va, format, &bad, &unused) == VA_STATUS_ERROR_INVALID_PARAMETER);
        bad = in;
        bad.layers[0].object_index[1] = bad.num_objects;
    } else {
        bad.layers[0].offset[1] = bad.layers[0].offset[0];
    }
    CHECK(prime_fixture_import(va, format, &bad, &unused) == VA_STATUS_ERROR_INVALID_PARAMETER);
    bad = in;
    bad.objects[0].drm_format_modifier = DRM_FORMAT_MOD_INVALID;
    CHECK(prime_fixture_import(va, format, &bad, &unused) == VA_STATUS_ERROR_INVALID_PARAMETER);

    if (tiled) {
        bad = in;
        bad.objects[0].drm_format_modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 0, 0, 0xfe, 2);
        CHECK(prime_fixture_import(va, format, &bad, &unused) == VA_STATUS_ERROR_INVALID_PARAMETER);
        bad = in;
        bad.layers[0].offset[1] += 256;
        CHECK(prime_fixture_import(va, format, &bad, &unused) == VA_STATUS_ERROR_INVALID_PARAMETER);
    }
    VA(prime_fixture_import(va, format, &in, &source));
    const unsigned out_uv = out.layers[0].offset[1];
    const unsigned stride = out.layers[0].pitch[0], uv_stride = out.layers[0].pitch[1];
    out.num_layers = 2;
    out.layers[0].num_planes = 1;
    out.layers[0].drm_format = depth == 8 ? DRM_FORMAT_R8 : DRM_FORMAT_R16;
    out.layers[1].num_planes = 1;
    out.layers[1].drm_format = depth == 8 ? DRM_FORMAT_GR88 : DRM_FORMAT_GR1616;
    out.layers[1].offset[0] = out_uv;
    out.layers[1].pitch[0] = uv_stride;
    out.layers[1].object_index[0] = split;
    VA(prime_fixture_import(va, format, &out, &dest));
    if (seed_tiled) {
        const size_t size = in.objects[0].size;
        unsigned char *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, in_fd, 0);
        CHECK(map != MAP_FAILED);
        cpu_sync(in_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
        const unsigned bytes = depth == 8 ? 1 : 2;
        const unsigned bh = in.objects[0].drm_format_modifier & 15;
        for (unsigned plane = 0; plane < 2; ++plane)
            for (unsigned y = 0; y < ((unsigned)height >> plane); ++y)
                for (unsigned x = 0; x < width; ++x) {
                    const uint16_t value = sample(x, y, plane, depth);
                    const size_t offset = in.layers[0].offset[plane] + prime_fixture_tiled_byte(x * bytes, y, in.layers[0].pitch[plane], bh);
                    CHECK(offset + bytes <= size);
                    map[offset] = value & 255;
                    if (depth != 8)
                        map[offset + 1] = value >> 8;
                }
        cpu_sync(in_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
        CHECK(munmap(map, size) == 0);
    }
    close(in_fd);
    close(out_fd);
    if (split) {
        close(in.objects[1].fd);
        close(out.objects[1].fd);
    }

    VAImageFormat image_format = {.fourcc = in.fourcc};
    VAImage image;
    VA(vaCreateImage(va, &image_format, width, height, &image));
    CHECK(image.pitches[0] == image.pitches[1]);
    void *map;
    VA(vaMapBuffer(va, image.buf, &map));
    for (unsigned plane = 0; plane < 2; ++plane)
        pixels((unsigned char *)map + image.offsets[plane], image.pitches[plane], plane, depth, 1);
    VA(vaUnmapBuffer(va, image.buf));
    if (!seed_tiled)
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
    CHECK(actual.num_objects == (unsigned)(1 + split) && actual.num_layers == 2 && actual.fourcc == image_format.fourcc);
    CHECK(actual.layers[0].offset[0] == out.layers[0].offset[0] && actual.layers[1].offset[0] == out_uv);
    CHECK(actual.layers[0].pitch[0] == stride && actual.layers[1].pitch[0] == uv_stride);
    CHECK(actual.objects[0].drm_format_modifier == out.objects[0].drm_format_modifier);
    VADRMPRIMESurfaceDescriptor composed;
    VA(vaExportSurfaceHandle(va, dest, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                            VA_EXPORT_SURFACE_COMPOSED_LAYERS | VA_EXPORT_SURFACE_READ_ONLY, &composed));
    CHECK(composed.num_objects == actual.num_objects && composed.num_layers == 1 && composed.layers[0].num_planes == 2);
    for (unsigned plane = 0; plane < 2; ++plane) {
        CHECK(composed.layers[0].object_index[plane] == actual.layers[plane].object_index[0]);
        CHECK(composed.layers[0].offset[plane] == actual.layers[plane].offset[0]);
        CHECK(composed.layers[0].pitch[plane] == actual.layers[plane].pitch[0]);
    }
    for (unsigned i = 0; i < composed.num_objects; ++i) {
        struct stat a, b;
        CHECK(fstat(actual.objects[i].fd, &a) == 0 && fstat(composed.objects[i].fd, &b) == 0);
        CHECK(a.st_dev == b.st_dev && a.st_ino == b.st_ino);
        close(composed.objects[i].fd);
    }

    VA(vaGetImage(va, dest, 0, 0, width, height, image.image_id));
    VA(vaMapBuffer(va, image.buf, &map));
    for (unsigned plane = 0; plane < 2; ++plane)
        pixels((unsigned char *)map + image.offsets[plane], image.pitches[plane], plane, depth, 0);
    VA(vaUnmapBuffer(va, image.buf));
    VA(vaDestroyImage(va, image.image_id));
    VA(vaDestroySurfaces(va, &source, 1));
    VA(vaDestroySurfaces(va, &dest, 1));
    VA(vaTerminate(va));
    close(fd);

    for (unsigned plane = 0; plane < 2; ++plane) {
        const unsigned object = actual.layers[plane].object_index[0];
        CHECK(object == plane * (unsigned)split);
        const int exported = actual.objects[object].fd;
        const size_t size = actual.objects[object].size;
        map = mmap(NULL, size, PROT_READ, MAP_SHARED, exported, 0);
        CHECK(map != MAP_FAILED);
        cpu_sync(exported, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        unsigned char *base = (unsigned char *)map + actual.layers[plane].offset[0];
        if (tiled)
            check_tiled(base, actual.layers[plane].pitch[0], plane, depth, actual.objects[object].drm_format_modifier & 15);
        else
            pixels(base, actual.layers[plane].pitch[0], plane, depth, 0);
        cpu_sync(exported, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
        CHECK(munmap(map, size) == 0);
    }
    for (unsigned i = 0; i < actual.num_objects; ++i)
        close(actual.objects[i].fd);
    printf("%s %s import, VIC copy, image readback and export lifetime agree byte for byte.\n",
           depth == 8 ? "NV12" : depth == 10 ? "P010" : "P012", tiled ? "block-linear" : split ? "split" : "shared");
    return 0;
}
