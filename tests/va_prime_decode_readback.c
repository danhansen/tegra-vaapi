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
#include <sys/stat.h>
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

static struct PackedImport {
    VASurfaceID surface;
    dev_t device;
    ino_t inode;
} packed_imports[128];
static unsigned packed_import_count;

static void import_y412(VADisplay va, unsigned width, unsigned height, VASurfaceID *id)
{
    // Allocate writable DMA-BUF storage through the existing PRIME fixture.
    VADRMPRIMESurfaceDescriptor desc = prime_fixture_object(va, VA_RT_FORMAT_YUV420, 2 * width, 3 * height);
    desc.fourcc = VA_FOURCC_Y412;
    desc.width = width;
    desc.height = height;
    desc.layers[0].drm_format = DRM_FORMAT_Y412;
    desc.layers[0].num_planes = 1;
    desc.layers[0].pitch[0] = 8 * width + 64;
    desc.layers[0].offset[0] = 4096;
    const unsigned pitch = desc.layers[0].pitch[0];
    const unsigned offset = desc.layers[0].offset[0];
    const size_t size = desc.objects[0].size;
    CHECK(offset + (size_t)pitch * height < size);

    if (!packed_import_count) {
        VADRMPRIMESurfaceDescriptor invalid = desc;
        invalid.layers[0].pitch[0] = 8 * width - 1;
        CHECK(prime_fixture_import(va, VA_RT_FORMAT_YUV444_12, &invalid, id) == VA_STATUS_ERROR_INVALID_PARAMETER);
        invalid = desc;
        invalid.layers[0].offset[0] = desc.objects[0].size;
        CHECK(prime_fixture_import(va, VA_RT_FORMAT_YUV444_12, &invalid, id) == VA_STATUS_ERROR_INVALID_PARAMETER);
        invalid = desc;
        invalid.objects[0].drm_format_modifier = DRM_FORMAT_MOD_INVALID;
        CHECK(prime_fixture_import(va, VA_RT_FORMAT_YUV444_12, &invalid, id) == VA_STATUS_ERROR_INVALID_PARAMETER);
        invalid = desc;
        invalid.layers[0].object_index[0] = 1;
        CHECK(prime_fixture_import(va, VA_RT_FORMAT_YUV444_12, &invalid, id) == VA_STATUS_ERROR_INVALID_PARAMETER);
    }

    const int fd = desc.objects[0].fd;
    unsigned char *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE};
    CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
    map[0] = 0xa5;
    for (unsigned row = 0; row < height; ++row)
        map[offset + row * (size_t)pitch + 8 * width] = 0xa5;
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
    CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
    CHECK(munmap(map, size) == 0);

    VA(prime_fixture_import(va, VA_RT_FORMAT_YUV444_12, &desc, id));
    struct stat info;
    CHECK(fstat(fd, &info) == 0 && packed_import_count < sizeof(packed_imports) / sizeof(packed_imports[0]));
    packed_imports[packed_import_count++] = (struct PackedImport){*id, info.st_dev, info.st_ino};
    close(fd);
}

static int y412_import_mode(void)
{
    const char *targets = getenv("VA_PRIME_TEST_TARGETS");
    return targets && !strcmp(targets, "y412-import");
}

static void check_import_identity(const VADRMPRIMESurfaceDescriptor *desc, VASurfaceID id)
{
    struct stat info;
    CHECK(fstat(desc->objects[0].fd, &info) == 0);
    for (unsigned i = 0; i < packed_import_count; ++i)
        if (packed_imports[i].surface == id) {
            CHECK(info.st_dev == packed_imports[i].device && info.st_ino == packed_imports[i].inode);
            return;
        }
    CHECK(0 && "missing imported Y412 surface");
}

VAStatus vaCreateSurfaces(VADisplay va, unsigned format, unsigned width, unsigned height,
                          VASurfaceID *surfaces, unsigned count, VASurfaceAttrib *attrs, unsigned attr_count)
{
    const char *targets = getenv("VA_PRIME_TEST_TARGETS");
    if (!targets)
        return real_create_surfaces(va, format, width, height, surfaces, count, attrs, attr_count);
    if (y412_import_mode()) {
        if (format != VA_RT_FORMAT_YUV444_12)
            return real_create_surfaces(va, format, width, height, surfaces, count, attrs, attr_count);
        CHECK(count);
        for (unsigned i = 0; i < count; ++i)
            import_y412(va, width, height, &surfaces[i]);
        return VA_STATUS_SUCCESS;
    }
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

static struct Snapshot packed_snapshot;
static int packed_surface_destroyed;

VAStatus vaDestroySurfaces(VADisplay va, VASurfaceID *surfaces, int count)
{
    typedef VAStatus (*DestroySurfaces)(VADisplay, VASurfaceID *, int);
    DestroySurfaces original = (DestroySurfaces)dlsym(RTLD_NEXT, "vaDestroySurfaces");
    CHECK(original);
    VAStatus status = original(va, surfaces, count);
    if (status == VA_STATUS_SUCCESS && packed_snapshot.desc.num_objects) {
        for (int i = 0; i < count; ++i)
            if (surfaces[i] == packed_snapshot.surface)
                packed_surface_destroyed = 1;
    }
    return status;
}

static uint64_t read_y412_export(const VADRMPRIMESurfaceDescriptor *desc, FILE *raw)
{
    CHECK(desc->fourcc == VA_FOURCC_Y412 && desc->num_objects == 1 && desc->num_layers == 1);
    CHECK(desc->objects[0].drm_format_modifier == DRM_FORMAT_MOD_LINEAR);
    CHECK(desc->layers[0].drm_format == DRM_FORMAT_Y412 && desc->layers[0].num_planes == 1);
    CHECK(desc->layers[0].object_index[0] == 0);
    const unsigned bytes = 8 * desc->width;
    const unsigned pitch = desc->layers[0].pitch[0];
    const unsigned offset = desc->layers[0].offset[0];
    const int imported = y412_import_mode();
    CHECK(imported ? (pitch == bytes + 64 && offset == 4096) : (pitch == bytes && !offset));
    const int fd = desc->objects[0].fd;
    const size_t size = desc->objects[0].size;
    CHECK(offset + (size_t)pitch * desc->height <= size);
    unsigned visible_width = desc->width, visible_height = desc->height;
    const char *visible = getenv("VA_PRIME_TEST_VISIBLE");
    if (raw && visible) {
        char trailing;
        CHECK(sscanf(visible, "%ux%u%c", &visible_width, &visible_height, &trailing) == 2);
        CHECK(visible_width && visible_height && visible_width <= desc->width && visible_height <= desc->height);
    }
    const unsigned char *map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
    uint64_t digest = UINT64_C(14695981039346656037);
    for (unsigned row = 0; row < desc->height; ++row) {
        const unsigned char *line = map + offset + row * (size_t)pitch;
        if (imported)
            CHECK(map[0] == 0xa5 && line[bytes] == 0xa5);
        for (unsigned byte = 0; byte < bytes; ++byte)
            digest = (digest ^ line[byte]) * UINT64_C(1099511628211);
        if (raw && row < visible_height)
            CHECK(fwrite(line, 8, visible_width, raw) == visible_width);
    }
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
    CHECK(munmap((void *)map, size) == 0);
    return digest;
}

__attribute__((destructor)) static void check_retained_exports(void)
{
    if (packed_snapshot.desc.num_objects) {
        CHECK(packed_surface_destroyed);
        CHECK(read_y412_export(&packed_snapshot.desc, NULL) == packed_snapshot.digest);
        close(packed_snapshot.desc.objects[0].fd);
        fprintf(stderr, "Y412 DMA-BUF remained valid after VA surface destruction.\n");
    }
    if (!count)
        return;
    for (unsigned i = 0; i < count; ++i) {
        CHECK(read_tiled_export(&snapshots[i].desc, NULL) == snapshots[i].digest);
        close(snapshots[i].desc.objects[0].fd);
    }
    if (!getenv("VA_PRIME_TEST_ALLOW_NO_REUSE"))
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

static VAStatus real_get_image(VADisplay va, VASurfaceID id, int x, int y,
                               unsigned width, unsigned height, VAImageID image)
{
    typedef VAStatus (*GetImage)(VADisplay, VASurfaceID, int, int, unsigned, unsigned, VAImageID);
    GetImage original = (GetImage)dlsym(RTLD_NEXT, "vaGetImage");
    return original ? original(va, id, x, y, width, height, image) : VA_STATUS_ERROR_OPERATION_FAILED;
}

VAStatus vaGetImage(VADisplay va, VASurfaceID id, int x, int y, unsigned width, unsigned height, VAImageID image)
{
    if (y412_import_mode()) {
        // A VPP destination can be an ordinary 4:2:0 surface. This
        // mode only overrides source allocation, not image downloads.
        const char *transform = getenv("VA_PRIME_TEST_VPP");
        if (transform)
            return real_get_image(va, id, x, y, width, height, image);
    }
    VADRMPRIMESurfaceDescriptor desc;
    VAStatus status = vaSyncSurface(va, id);
    if (status != VA_STATUS_SUCCESS)
        return status;
    status = vaExportSurfaceHandle(va, id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &desc);
    if (status != VA_STATUS_SUCCESS)
        return status;
    if (desc.fourcc == VA_FOURCC_Y412) {
        CHECK(!x && !y && width == desc.width && height == desc.height);
        const uint64_t digest = read_y412_export(&desc, stdout);
        if (!packed_snapshot.desc.num_objects) {
            VADRMPRIMESurfaceDescriptor alternate;
            const VAStatus writable = vaExportSurfaceHandle(va, id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                                             VA_EXPORT_SURFACE_WRITE_ONLY, &alternate);
            if (y412_import_mode()) {
                VA(writable);
                check_import_identity(&alternate, id);
                close(alternate.objects[0].fd);
            } else {
                CHECK(writable == VA_STATUS_ERROR_INVALID_SURFACE);
            }
            VA(vaExportSurfaceHandle(va, id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
               VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &alternate));
            CHECK(read_y412_export(&alternate, NULL) == digest);
            close(alternate.objects[0].fd);
            packed_snapshot = (struct Snapshot){id, desc, digest};
            packed_snapshot.desc.objects[0].fd = dup(desc.objects[0].fd);
            CHECK(packed_snapshot.desc.objects[0].fd >= 0);
        }
        if (y412_import_mode()) {
            check_import_identity(&desc, id);
            if (packed_snapshot.surface == id)
                packed_snapshot.digest = digest;
        }
        close(desc.objects[0].fd);
        return real_get_image(va, id, x, y, width, height, image);
    }

    if (y412_import_mode()) {
        for (unsigned i = 0; i < desc.num_objects; ++i)
            close(desc.objects[i].fd);
        return real_get_image(va, id, x, y, width, height, image);
    }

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

    return real_get_image(va, id, x, y, width, height, image);
}
