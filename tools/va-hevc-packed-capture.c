#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <va/va.h>
#include <va/va_enc_hevc.h>

static _Thread_local VAEncPackedHeaderParameterBuffer pending;

/* Diagnostic interposer for a guarded, single-stream FFmpeg process. */
static const char *capture_path(void)
{
    const char *path = getenv("TEGRA_HEVC_PACKED_CAPTURE");
    const char *guard = getenv("TEGRA_DRM_BLOCK_SUBMIT");
    return path && *path && guard && strcmp(guard, "1") == 0 ? path : NULL;
}

static int packed_probe(VAProfile profile, VAEntrypoint entrypoint)
{
    return capture_path() &&
        (profile == VAProfileHEVCMain || profile == VAProfileHEVCMain10) &&
        entrypoint == VAEntrypointEncSlice;
}

VAStatus vaGetConfigAttributes(VADisplay display, VAProfile profile, VAEntrypoint entrypoint,
                              VAConfigAttrib *attributes, int count)
{
    __typeof__(&vaGetConfigAttributes) real = dlsym(RTLD_NEXT, "vaGetConfigAttributes");
    VAStatus result = real(display, profile, entrypoint, attributes, count);
    if (result == VA_STATUS_SUCCESS && packed_probe(profile, entrypoint)) {
        const int cu16 = getenv("TEGRA_HEVC_PACKED_CAPTURE_CU16") != NULL;
        for (int i = 0; i < count; ++i) {
            if (attributes[i].type == VAConfigAttribEncPackedHeaders) {
                attributes[i].value = VA_ENC_PACKED_HEADER_SEQUENCE;
            } else if (cu16 && attributes[i].type == VAConfigAttribEncHEVCBlockSizes &&
                       attributes[i].value != VA_ATTRIB_NOT_SUPPORTED) {
                VAConfigAttribValEncHEVCBlockSizes sizes = { .value = attributes[i].value };
                sizes.bits.log2_min_luma_coding_block_size_minus3 = 1;
                attributes[i].value = sizes.value;
            }
        }
    }
    return result;
}

VAStatus vaCreateConfig(VADisplay display, VAProfile profile, VAEntrypoint entrypoint,
                        VAConfigAttrib *attributes, int count, VAConfigID *config)
{
    __typeof__(&vaCreateConfig) real = dlsym(RTLD_NEXT, "vaCreateConfig");
    if (!packed_probe(profile, entrypoint))
        return real(display, profile, entrypoint, attributes, count, config);
    if (count < 0 || count > 32 || (count && !attributes))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    VAConfigAttrib forwarded[32];
    if (count)
        memcpy(forwarded, attributes, (size_t) count * sizeof(*attributes));
    for (int i = 0; i < count; ++i)
        if (forwarded[i].type == VAConfigAttribEncPackedHeaders)
            forwarded[i].value = 0;
    return real(display, profile, entrypoint, forwarded, count, config);
}

VAStatus vaCreateBuffer(VADisplay display, VAContextID context, VABufferType type,
                        unsigned size, unsigned elements, void *data, VABufferID *buffer)
{
    __typeof__(&vaCreateBuffer) real = dlsym(RTLD_NEXT, "vaCreateBuffer");
    const char *path = capture_path();
    if (!path)
        return real(display, context, type, size, elements, data, buffer);
    if (type == VAEncPackedHeaderParameterBufferType) {
        if (size != sizeof(pending) || elements != 1 || !data)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        memcpy(&pending, data, size);
        if (pending.type != VAEncPackedHeaderSequence)
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        /* The probe stops before vaRenderPicture. Give the application a
         * disposable buffer handle to free with its other frame buffers. */
        return real(display, context, VAEncMiscParameterBufferType, size, elements, data, buffer);
    }
    if (type == VAEncPackedHeaderDataBufferType) {
        if (pending.type != VAEncPackedHeaderSequence || !data || elements != 1 ||
            !size || size > 8192 || pending.bit_length > 8U * size ||
            pending.bit_length <= 8U * (size - 1U))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        FILE *file = fopen(path, "wbx");
        if (!file)
            return VA_STATUS_ERROR_OPERATION_FAILED;
        const size_t written = fwrite(data, 1, size, file);
        if (fclose(file) != 0 || written != size)
            return VA_STATUS_ERROR_OPERATION_FAILED;
        fprintf(stderr, "captured HEVC packed sequence: %u bits, emulation bytes=%u\n",
                pending.bit_length, pending.has_emulation_bytes);
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
    return real(display, context, type, size, elements, data, buffer);
}
