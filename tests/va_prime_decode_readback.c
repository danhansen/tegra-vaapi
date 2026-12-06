// Exercise PRIME2 readback in FFmpeg's VA download path. Build as a preload library.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <linux/dma-buf.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drmcommon.h>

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
    unsigned sample = desc.fourcc == VA_FOURCC_NV12 ? 1 : desc.fourcc == VA_FOURCC_P010 ? 2 : 0;
    if (desc.num_objects != 1 || desc.num_layers != 1 || desc.layers[0].num_planes != 2 || !sample ||
        x || y || width != desc.width || height != desc.height) {
        status = VA_STATUS_ERROR_INVALID_PARAMETER;
    } else {
        const int fd = desc.objects[0].fd;
        const size_t size = desc.objects[0].size;
        const unsigned char *map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
        struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
        if (map == MAP_FAILED || ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) != 0) {
            status = VA_STATUS_ERROR_OPERATION_FAILED;
        } else {
            // vaImage IDs do not expose the VAImage buffer or layout here.
            // Rely on FFmpeg's normal download for its image and save the raw
            // export independently for the software byte oracle.
            for (unsigned plane = 0; plane < 2 && status == VA_STATUS_SUCCESS; ++plane) {
                const unsigned pitch = desc.layers[0].pitch[plane];
                const unsigned offset = desc.layers[0].offset[plane];
                const unsigned rows = height >> plane;
                if (!rows || pitch < width * sample || offset + (rows - 1) * (size_t)pitch + width * sample > size) {
                    status = VA_STATUS_ERROR_INVALID_PARAMETER;
                    break;
                }
                for (unsigned row = 0; row < rows; ++row)
                    if (fwrite(map + offset + row * (size_t)pitch, sample, width, stdout) != width) {
                        status = VA_STATUS_ERROR_OPERATION_FAILED;
                        break;
                    }
            }
            sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
            if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) != 0)
                status = VA_STATUS_ERROR_OPERATION_FAILED;
        }
        if (map != MAP_FAILED)
            munmap((void *)map, size);
    }
    for (unsigned i = 0; i < desc.num_objects; ++i)
        close(desc.objects[i].fd);
    if (status != VA_STATUS_SUCCESS)
        return status;

    typedef VAStatus (*GetImage)(VADisplay, VASurfaceID, int, int, unsigned, unsigned, VAImageID);
    GetImage original = (GetImage)dlsym(RTLD_NEXT, "vaGetImage");
    return original ? original(va, id, x, y, width, height, image) : VA_STATUS_ERROR_OPERATION_FAILED;
}
