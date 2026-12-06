#pragma once

#if __has_include(<drm_fourcc.h>)
#include <drm_fourcc.h>
#else
#include <drm/drm_fourcc.h>
#endif

#include <va/va.h>
#include <va/va_drmcommon.h>

static VAStatus prime_fixture_import(VADisplay va, unsigned format, VADRMPRIMESurfaceDescriptor *descriptor, VASurfaceID *id)
{
    VASurfaceAttrib attrs[2] = {
        {VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_SETTABLE,
            {.type = VAGenericValueTypeInteger, .value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2}},
        {VASurfaceAttribExternalBufferDescriptor, VA_SURFACE_ATTRIB_SETTABLE,
            {.type = VAGenericValueTypePointer, .value.p = descriptor}},
    };
    return vaCreateSurfaces(va, format, descriptor->width, descriptor->height, id, 1, attrs, 2);
}

static VADRMPRIMESurfaceDescriptor prime_fixture_object(VADisplay va, unsigned format, unsigned width, unsigned height)
{
    VASurfaceID storage;
    VA(vaCreateSurfaces(va, format, width, height + 80, &storage, 1, NULL, 0));
    VADRMPRIMESurfaceDescriptor descriptor;
    VA(vaExportSurfaceHandle(va, storage, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                            VA_EXPORT_SURFACE_COMPOSED_LAYERS | VA_EXPORT_SURFACE_READ_WRITE, &descriptor));
    VA(vaDestroySurfaces(va, &storage, 1));
    descriptor.height = height;
    descriptor.layers[0].offset[0] = 4096;
    descriptor.layers[0].offset[1] = 8192 + (height + 16) * descriptor.layers[0].pitch[0];
    CHECK(descriptor.layers[0].offset[1] + (height / 2) * descriptor.layers[0].pitch[1] <=
          descriptor.objects[0].size);
    return descriptor;
}

static inline VADRMPRIMESurfaceDescriptor prime_fixture_split(VADisplay va, unsigned format, unsigned width,
                                                             unsigned height)
{
    VADRMPRIMESurfaceDescriptor descriptor = prime_fixture_object(va, format, width, height);
    const VADRMPRIMESurfaceDescriptor chroma = prime_fixture_object(va, format, width + 256, height);
    descriptor.num_objects = 2;
    descriptor.objects[1] = chroma.objects[0];
    descriptor.layers[0].object_index[1] = 1;
    descriptor.layers[0].pitch[1] = chroma.layers[0].pitch[0];
    descriptor.layers[0].offset[1] = 8192;
    CHECK(descriptor.layers[0].pitch[0] != descriptor.layers[0].pitch[1]);
    return descriptor;
}

static inline VADRMPRIMESurfaceDescriptor prime_fixture_tiled_layout(VADisplay va, unsigned format, unsigned width,
                                                                    unsigned height, unsigned block_height)
{
    // Allocate enough storage for GOB-rounded plane heights and a plane gap.
    VADRMPRIMESurfaceDescriptor desc = prime_fixture_object(va, format, width, height + 64);
    const unsigned pitch = (width * (format == VA_RT_FORMAT_YUV420_10 ? 2 : 1) + 63) & ~63U;
    CHECK(block_height <= 5);
    const unsigned lines = 8U << block_height;
    const unsigned luma = pitch * ((height + lines - 1) & ~(lines - 1));
    const unsigned chroma = pitch * ((height / 2 + lines - 1) & ~(lines - 1));
    const unsigned offset = luma + (512U << block_height);
    CHECK(offset + chroma <= desc.objects[0].size);
    desc.height = height;
    desc.objects[0].drm_format_modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 0, 0xfe, block_height);
    desc.layers[0].pitch[0] = desc.layers[0].pitch[1] = pitch;
    desc.layers[0].offset[0] = 0;
    desc.layers[0].offset[1] = offset;
    return desc;
}

static inline VADRMPRIMESurfaceDescriptor prime_fixture_tiled(VADisplay va, unsigned format, unsigned width,
                                                             unsigned height)
{
    return prime_fixture_tiled_layout(va, format, width, height, 2);
}

// Independent byte addressing from the NVIDIA TRM's 16Bx2 XBAR GOB equations.
static inline size_t prime_fixture_tiled_byte(unsigned x, unsigned y, unsigned pitch, unsigned block_height)
{
    const unsigned gobs = 1U << block_height;
    const size_t block = (y / (8 * gobs)) * (size_t)pitch * 8 * gobs + (x / 64) * 512 * gobs;
    const unsigned gob = (y / 8 % gobs) * 512;
    return block + gob + (x % 64 / 32) * 256 + (y % 8 / 4) * 128 +
           (x % 32 / 16) * 64 + (y % 4) * 16 + x % 16;
}
