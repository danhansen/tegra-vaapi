// Test-only adaptation for the pinned FFmpeg scale_vaapi output pool.
// Stock FFmpeg does not supply a usage hint to this 854x480 NV12 pool.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <inttypes.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <va/va.h>
#include <va/va_drmcommon.h>

VAStatus vaCreateSurfaces(VADisplay display, unsigned int format, unsigned int width,
                          unsigned int height, VASurfaceID *surfaces, unsigned int count,
                          VASurfaceAttrib *attributes, unsigned int num_attributes)
{
    VAStatus (*create)(VADisplay, unsigned int, unsigned int, unsigned int, VASurfaceID *,
                       unsigned int, VASurfaceAttrib *, unsigned int) = dlsym(RTLD_NEXT, "vaCreateSurfaces");
    if (!create)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    if (format != VA_RT_FORMAT_YUV420 || width != 854 || height != 480)
        return create(display, format, width, height, surfaces, count, attributes, num_attributes);
    for (unsigned i = 0; i < num_attributes; ++i)
        if (attributes[i].type == VASurfaceAttribUsageHint)
            return create(display, format, width, height, surfaces, count, attributes, num_attributes);

    const int explicit_linear = getenv("TEGRA_TEST_VPP_LINEAR") != NULL;
    const unsigned extra = explicit_linear ? 2 : 1;
    VASurfaceAttrib *hinted = calloc((size_t)num_attributes + extra, sizeof(*hinted));
    if (!hinted)
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    if (num_attributes)
        memcpy(hinted, attributes, num_attributes * sizeof(*hinted));
    hinted[num_attributes] = (VASurfaceAttrib){
        .type = VASurfaceAttribUsageHint,
        .flags = VA_SURFACE_ATTRIB_SETTABLE,
        .value = {.type = VAGenericValueTypeInteger, .value.i =
                  VA_SURFACE_ATTRIB_USAGE_HINT_VPP_WRITE | VA_SURFACE_ATTRIB_USAGE_HINT_ENCODER},
    };
    uint64_t linear = 0;
    VADRMFormatModifierList modifiers = {1, &linear};
    if (explicit_linear)
        hinted[num_attributes + 1] = (VASurfaceAttrib){
            .type = VASurfaceAttribDRMFormatModifiers,
            .flags = VA_SURFACE_ATTRIB_SETTABLE,
            .value = {.type = VAGenericValueTypePointer, .value.p = &modifiers},
        };
    const VAStatus status = create(display, format, width, height, surfaces, count, hinted, num_attributes + extra);
    free(hinted);
    return status;
}


// Write one luma byte through a writable PRIME export in the readback test.
VAStatus vaExportSurfaceHandle(VADisplay display, VASurfaceID surface, uint32_t memory,
                               uint32_t flags, void *description)
{
    VAStatus (*export_surface)(VADisplay, VASurfaceID, uint32_t, uint32_t, void *) =
        dlsym(RTLD_NEXT, "vaExportSurfaceHandle");
    if (!export_surface)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    const VAStatus status = export_surface(display, surface, memory, flags, description);
    if (status != VA_STATUS_SUCCESS || !getenv("TEGRA_TEST_PRIME_WRITE") ||
        memory != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 ||
        (flags & VA_EXPORT_SURFACE_READ_WRITE) != VA_EXPORT_SURFACE_READ_WRITE)
        return status;

    const VADRMPRIMESurfaceDescriptor *desc = description;
    if (desc->fourcc != VA_FOURCC_NV12 || desc->width != 854 || desc->height != 480 ||
        desc->num_objects != 1 || !desc->num_layers || desc->layers[0].offset[0] >= desc->objects[0].size)
        return status;
    const int fd = desc->objects[0].fd;
    const size_t size = desc->objects[0].size;
    unsigned char *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    struct stat identity;
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW};
    if (map == MAP_FAILED || fstat(fd, &identity) != 0 || ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) != 0) {
        perror("VAAPI writable export test");
        exit(1);
    }
    unsigned char *first = map + desc->layers[0].offset[0];
    const unsigned before = *first;
    *first = 254;
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
    if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) != 0 || munmap(map, size) != 0) {
        perror("VAAPI writable export test cleanup");
        exit(1);
    }
    fprintf(stderr, "PRIME write test surface=%u inode=%ju before=%u after=254\n",
            surface, (uintmax_t)identity.st_ino, before);
    return status;
}
