// Exercise PRIME2 readback in FFmpeg's VA download path. Build as a preload library.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <linux/dma-buf.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drmcommon.h>

typedef VAStatus (*CreateSurfaces)(VADisplay, unsigned, unsigned, unsigned, VASurfaceID *,
                                   unsigned, VASurfaceAttrib *, unsigned);

static VAStatus real_create_surfaces(VADisplay va, unsigned format, unsigned width, unsigned height,
                                    VASurfaceID *surfaces, unsigned count, VASurfaceAttrib *attrs,
                                    unsigned attr_count)
{
    CreateSurfaces original = (CreateSurfaces)dlsym(RTLD_NEXT, "vaCreateSurfaces");
    return original ? original(va, format, width, height, surfaces, count, attrs, attr_count)
                    : VA_STATUS_ERROR_OPERATION_FAILED;
}

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define VA(x) CHECK((x) == VA_STATUS_SUCCESS)
#define vaCreateSurfaces real_create_surfaces
#include "va_prime_fixture.h"
#undef vaCreateSurfaces

static int allocated_height(const char *targets)
{
    if (targets && !strcmp(targets, "allocated"))
        return 4;
    if (targets && !strcmp(targets, "allocated-copy"))
        return 2;
    return -1;
}

VAStatus vaCreateSurfaces(VADisplay va, unsigned format, unsigned width, unsigned height,
                          VASurfaceID *surfaces, unsigned count, VASurfaceAttrib *attrs, unsigned attr_count)
{
    const char *targets = getenv("VA_PRIME_TEST_TARGETS");
    if (!targets)
        return real_create_surfaces(va, format, width, height, surfaces, count, attrs, attr_count);
    CHECK((format == VA_RT_FORMAT_YUV420 || format == VA_RT_FORMAT_YUV420_10 || format == VA_RT_FORMAT_YUV420_12) && count);
    const int split = !strcmp(targets, "split");
    const int tiled = !strcmp(targets, "tiled");
    const int bh = allocated_height(targets);
    if (bh >= 0) {
        uint64_t modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 0, 0xfe, bh);
        VADRMFormatModifierList *lists = calloc(count, sizeof(*lists));
        CHECK(lists);
        for (unsigned i = 0; i < count; ++i)
            lists[i] = (VADRMFormatModifierList){1, &modifier};
        VASurfaceAttrib request = {VASurfaceAttribDRMFormatModifiers, VA_SURFACE_ATTRIB_SETTABLE,
            {.type = VAGenericValueTypePointer, .value.p = lists}};
        VAStatus status = real_create_surfaces(va, format, width, height, surfaces, count, &request, 1);
        free(lists);
        return status;
    }
    CHECK(split || tiled || !strcmp(targets, "single"));
    for (unsigned i = 0; i < count; ++i) {
        VADRMPRIMESurfaceDescriptor descriptor = tiled ? prime_fixture_tiled(va, format, width, height)
            : split ? prime_fixture_split(va, format, width, height)
                    : prime_fixture_object(va, format, width, height);
        VA(prime_fixture_import(va, format, &descriptor, &surfaces[i]));
        for (unsigned j = 0; j < descriptor.num_objects; ++j)
            close(descriptor.objects[j].fd);
    }
    fprintf(stderr, "Imported %u %s PRIME2 surfaces at %ux%u.\n", count, targets, width, height);
    return VA_STATUS_SUCCESS;
}

static struct Snapshot {
    VASurfaceID surface;
    VADRMPRIMESurfaceDescriptor desc;
    uint64_t digest;
} snapshots[32];
static unsigned count, remaps;

static uint64_t read_tiled_export(const VADRMPRIMESurfaceDescriptor *desc, FILE *raw)
{
    CHECK(desc->num_objects == 1 && desc->num_layers == 2);
    const unsigned bh = desc->objects[0].drm_format_modifier & 15;
    const unsigned mask = (8U << bh) - 1;
    CHECK(desc->fourcc == VA_FOURCC_NV12 || desc->fourcc == VA_FOURCC_P010 || desc->fourcc == VA_FOURCC_P012);
    const unsigned bytes = desc->width * (desc->fourcc == VA_FOURCC_NV12 ? 1 : 2);
    const int fd = desc->objects[0].fd;
    const size_t size = desc->objects[0].size;
    const unsigned char *map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    unsigned char *line = malloc(bytes);
    CHECK(line);
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
    uint64_t digest = UINT64_C(14695981039346656037);
    for (unsigned plane = 0; plane < 2; ++plane) {
        CHECK(desc->layers[plane].num_planes == 1 && desc->layers[plane].object_index[0] == 0);
        const unsigned offset = desc->layers[plane].offset[0];
        const unsigned pitch = desc->layers[plane].pitch[0];
        const unsigned rows = desc->height >> plane;
        CHECK(pitch >= bytes && offset + (size_t)pitch * ((rows + mask) & ~mask) <= size);
        for (unsigned y = 0; y < rows; ++y) {
            for (unsigned x = 0; x < bytes; ++x) {
                line[x] = map[offset + prime_fixture_tiled_byte(x, y, pitch, bh)];
                digest = (digest ^ line[x]) * UINT64_C(1099511628211);
            }
            if (raw)
                CHECK(fwrite(line, 1, bytes, raw) == bytes);
        }
    }
    free(line);
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
    CHECK(munmap((void *)map, size) == 0);
    return digest;
}

__attribute__((destructor)) static void check_retained_exports(void)
{
    if (!count)
        return;
    for (unsigned i = 0; i < count; ++i) {
        CHECK(read_tiled_export(&snapshots[i].desc, NULL) == snapshots[i].digest);
        close(snapshots[i].desc.objects[0].fd);
    }
    CHECK(remaps);
    fprintf(stderr, "%u retained DMA-BUFs remained valid after %u VA surface reuses.\n", count, remaps);
}

VAStatus vaExportSurfaceHandle(VADisplay va, VASurfaceID id, uint32_t memory, uint32_t flags, void *descriptor)
{
    typedef VAStatus (*ExportSurface)(VADisplay, VASurfaceID, uint32_t, uint32_t, void *);
    ExportSurface original = (ExportSurface)dlsym(RTLD_NEXT, "vaExportSurfaceHandle");
    CHECK(original);
    VAStatus status = original(va, id, memory, flags, descriptor);
    const int bh = allocated_height(getenv("VA_PRIME_TEST_TARGETS"));
    if (status != VA_STATUS_SUCCESS || bh < 0)
        return status;
    CHECK(memory == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 && flags & VA_EXPORT_SURFACE_READ_ONLY);
    const VADRMPRIMESurfaceDescriptor *desc = descriptor;
    CHECK(desc->objects[0].drm_format_modifier == DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 0, 0xfe, bh));
    const uint64_t digest = read_tiled_export(desc, stdout);
    for (unsigned i = 0; i < count; ++i)
        if (snapshots[i].surface == id) {
            CHECK(digest != snapshots[i].digest);
            ++remaps;
            return status;
        }
    CHECK(count < sizeof(snapshots) / sizeof(snapshots[0]));
    snapshots[count] = (struct Snapshot){id, *desc, digest};
    snapshots[count].desc.objects[0].fd = dup(desc->objects[0].fd);
    CHECK(snapshots[count].desc.objects[0].fd >= 0);
    ++count;
    return status;
}

VAStatus vaGetImage(VADisplay va, VASurfaceID id, int x, int y, unsigned width, unsigned height, VAImageID image)
{
    VADRMPRIMESurfaceDescriptor desc;
    VAStatus status = vaSyncSurface(va, id);
    if (status != VA_STATUS_SUCCESS)
        return status;
    status = vaExportSurfaceHandle(va, id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &desc);
    if (status != VA_STATUS_SUCCESS)
        return status;
    // The test consumes the actual export without routing it back through VA.
    unsigned sample = desc.fourcc == VA_FOURCC_NV12 ? 1
        : (desc.fourcc == VA_FOURCC_P010 || desc.fourcc == VA_FOURCC_P012) ? 2 : 0;
    const char *targets = getenv("VA_PRIME_TEST_TARGETS");
    const unsigned objects = targets && !strcmp(targets, "split") ? 2 : 1;
    const int tiled = targets && !strcmp(targets, "tiled");
    if (desc.num_objects != objects || desc.num_layers != 1 || desc.layers[0].num_planes != 2 || !sample ||
        x || y || width != desc.width || height != desc.height) {
        status = VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    // Save the DMA-BUF bytes independently of the ordinary VA image transfer.
    for (unsigned plane = 0; plane < 2 && status == VA_STATUS_SUCCESS; ++plane) {
        const unsigned object = desc.layers[0].object_index[plane];
        CHECK(object == (objects == 2 ? plane : 0));
        const int fd = desc.objects[object].fd;
        const size_t size = desc.objects[object].size;
        const unsigned pitch = desc.layers[0].pitch[plane];
        const unsigned offset = desc.layers[0].offset[plane];
        const unsigned rows = height >> plane;
        CHECK(rows && pitch >= width * sample);
        const uint64_t modifier = desc.objects[object].drm_format_modifier;
        if (tiled) {
            CHECK(modifier == DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 0, 0xfe, 2));
            CHECK(offset + pitch * (size_t)((rows + 31) & ~31U) <= size);
        } else {
            CHECK(modifier == DRM_FORMAT_MOD_LINEAR);
            CHECK(offset + (rows - 1) * (size_t)pitch + width * sample <= size);
            if (targets)
                CHECK(offset != 0);
        }
        const unsigned char *map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
        CHECK(map != MAP_FAILED);
        struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
        CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
        unsigned char *line = tiled ? malloc(width * sample) : NULL;
        CHECK(!tiled || line);
        for (unsigned row = 0; row < rows; ++row) {
            const unsigned char *data = map + offset + row * (size_t)pitch;
            if (tiled) {
                for (unsigned x = 0; x < width * sample; ++x)
                    line[x] = map[offset + prime_fixture_tiled_byte(x, row, pitch, modifier & 15)];
                data = line;
            }
            CHECK(fwrite(data, sample, width, stdout) == width);
        }
        free(line);
        sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
        CHECK(munmap((void *)map, size) == 0);
    }
    for (unsigned i = 0; i < desc.num_objects; ++i)
        close(desc.objects[i].fd);
    if (status != VA_STATUS_SUCCESS)
        return status;

    typedef VAStatus (*GetImage)(VADisplay, VASurfaceID, int, int, unsigned, unsigned, VAImageID);
    GetImage original = (GetImage)dlsym(RTLD_NEXT, "vaGetImage");
    return original ? original(va, id, x, y, width, height, image) : VA_STATUS_ERROR_OPERATION_FAILED;
}
