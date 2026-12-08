#pragma once

#include <stdint.h>
#include <va/va.h>
#include <va/va_dec_hevc.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Resolve through vaGetLibFunc(display, VA_TEGRA_HEVC_MULTIVIEW_V1).
 * This hook uses a normal HEVC Main10 decode context and private P010 surfaces.
 * Each picture contains one VCL Annex B slice and only its temporal references.
 * The base surface from this pair supplies the enhancement's inter-layer input.
 * V1 accepts progressive 4:2:0 with inline short-term RPS, without tiles.
 * The driver copies the input records before returning. Synchronize either
 * output through vaSyncSurface; publication covers both surfaces together. */
#define VA_TEGRA_HEVC_MULTIVIEW_V1 "vaTegraSubmitHevcMultiviewV1"

typedef struct {
    VAPictureParameterBufferHEVC picture;
    const VAIQMatrixBufferHEVC *scaling_lists;
    const uint8_t *annex_b;
    uint32_t annex_b_size;
} VATegraHEVCMultiviewEyeV1;

typedef struct {
    VATegraHEVCMultiviewEyeV1 eyes[2]; /* Base followed by enhancement. */
    uint32_t enhancement_layer_id;
    uint32_t enhancement_pps_id;
    uint32_t flags;
} VATegraHEVCMultiviewPairV1;

enum {
    VA_TEGRA_HEVC_MV_DEFAULT_REFS = 1U << 0,
    VA_TEGRA_HEVC_MV_ONE_ACTIVE_REF = 1U << 1,
    VA_TEGRA_HEVC_MV_POC_LSB_ABSENT = 1U << 2
};

typedef VAStatus (*VATegraSubmitHEVCMultiviewV1)(VADisplay display, VAContextID context,
                                                const VATegraHEVCMultiviewPairV1 *pair);

#ifdef __cplusplus
}
#endif
