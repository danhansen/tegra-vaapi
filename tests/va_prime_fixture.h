#pragma once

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
