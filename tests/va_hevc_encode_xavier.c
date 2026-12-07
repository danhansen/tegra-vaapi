// Validate public HEVC encode, coded buffers, and late coded reconstruction reads.
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_hevc.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define VA(x) do { VAStatus s_ = (x); if (s_ != VA_STATUS_SUCCESS) { \
    fprintf(stderr, "%s: %s\n", #x, vaErrorStr(s_)); exit(1); } } while (0)

#include "va_prime_fixture.h"

enum { frames = 4 };
enum vui_mode {
    vui_none, vui_extended, vui_unspecified, vui_table, vui_inherit, vui_bad_sar, vui_bad_timing,
};

enum prefix_mode { prefix_none, prefix_valid, prefix_missing_data, prefix_wrong_aud, prefix_legacy };

struct geometry {
    unsigned width, height, coded_width, coded_height;
    unsigned depth, full_chroma;
    enum vui_mode vui;
    enum prefix_mode prefix;
    unsigned cu16, cu16_cqp, cqp_transition, intra_period;
    unsigned lossless, lossless_qp_offset;
    unsigned vui_restriction;
};

static VAStatus submit(VADisplay va, VAContextID context, VASurfaceID source, VASurfaceID recon,
                       VASurfaceID ref, VABufferID coded, unsigned frame, struct geometry g,
                       unsigned level, unsigned tier, unsigned rate, int rate_update)
{
    VAEncSequenceParameterBufferHEVC sequence = {
        .general_profile_idc = g.full_chroma ? 4 : g.depth == 10 ? 2 : 1, .general_level_idc = level, .general_tier_flag = tier,
        .intra_period = g.intra_period, .intra_idr_period = g.intra_period, .ip_period = 1,
        .pic_width_in_luma_samples = g.coded_width, .pic_height_in_luma_samples = g.coded_height,
        .log2_min_luma_coding_block_size_minus3 = g.cu16,
        .log2_diff_max_min_luma_coding_block_size = g.cu16 ? 1 : 2,
        .log2_diff_max_min_transform_block_size = 3,
        .max_transform_hierarchy_depth_inter = 3,
        .max_transform_hierarchy_depth_intra = 3,
    };
    sequence.seq_fields.bits.chroma_format_idc = g.full_chroma ? 3 : 1;
    sequence.seq_fields.bits.bit_depth_luma_minus8 = g.depth - 8;
    sequence.seq_fields.bits.bit_depth_chroma_minus8 = g.depth - 8;
    sequence.seq_fields.bits.amp_enabled_flag = 1;
    sequence.seq_fields.bits.sample_adaptive_offset_enabled_flag = 1;
    if (g.vui != vui_none) {
        sequence.vui_parameters_present_flag = 1;
        sequence.vui_fields.bits.aspect_ratio_info_present_flag = 1;
        sequence.vui_fields.bits.neutral_chroma_indication_flag = g.vui == vui_unspecified;
        sequence.aspect_ratio_idc = g.vui == vui_table ? 14 : 255;
        if (g.vui_restriction) {
            sequence.vui_fields.bits.bitstream_restriction_flag = 1;
            sequence.vui_fields.bits.motion_vectors_over_pic_boundaries_flag = 1;
            sequence.vui_fields.bits.restricted_ref_pic_lists_flag = 1;
            sequence.vui_fields.bits.log2_max_mv_length_horizontal = g.vui_restriction == 1 ? 15 : 14;
            sequence.vui_fields.bits.log2_max_mv_length_vertical = 15;
        }
        if (g.vui != vui_table) {
            sequence.sar_width = g.vui == vui_bad_sar ? 65536 : g.vui == vui_unspecified ? 0 : 7;
            sequence.sar_height = 5;
            sequence.vui_fields.bits.vui_timing_info_present_flag = 1;
            sequence.vui_num_units_in_tick = g.vui == vui_bad_timing ? 0 : 2002;
            sequence.vui_time_scale = 60000;
        }
    }
    VAEncPictureParameterBufferHEVC picture = {
        .decoded_curr_pic = {.picture_id = recon, .pic_order_cnt = (int)frame},
        .coded_buf = coded, .pic_init_qp = 26, .nal_unit_type = frame ? 1 : 19,
        .collocated_ref_pic_index = 0xff,
    };
    picture.pic_fields.bits.idr_pic_flag = !frame;
    picture.pic_fields.bits.reference_pic_flag = 1;
    picture.pic_fields.bits.coding_type = frame ? 2 : 1;
    picture.pic_fields.bits.transform_skip_enabled_flag = 1;
    picture.pic_fields.bits.cu_qp_delta_enabled_flag = g.cu16 && !g.cu16_cqp;
    picture.pic_fields.bits.transquant_bypass_enabled_flag = g.lossless;
    picture.diff_cu_qp_delta_depth = g.cu16_cqp ? 2 : 0;
    picture.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1;
    for (unsigned i = 0; i < 15; ++i)
        picture.reference_frames[i].picture_id = VA_INVALID_SURFACE;
    int qp_delta = g.cu16_cqp ? -2 : -9;
    if (g.cqp_transition)
        qp_delta = frame ? 2 : -6;
    if (g.lossless)
        qp_delta = -26 - 6 * ((int)g.depth - 8) + (int)g.lossless_qp_offset;
    VAEncSliceParameterBufferHEVC slice = {
        .num_ctu_in_slice = g.coded_width / 32 * (g.coded_height / 32),
        .slice_type = frame ? 1 : 2, .slice_qp_delta = qp_delta,
    };
    slice.slice_fields.bits.last_slice_of_pic_flag = 1;
    slice.slice_fields.bits.slice_sao_luma_flag = 1;
    slice.slice_fields.bits.slice_sao_chroma_flag = 1;
    slice.slice_fields.bits.slice_loop_filter_across_slices_enabled_flag = g.cu16;
    for (unsigned i = 0; i < 15; ++i) {
        slice.ref_pic_list0[i].picture_id = VA_INVALID_SURFACE;
        slice.ref_pic_list1[i].picture_id = VA_INVALID_SURFACE;
    }
    if (frame) {
        picture.reference_frames[0] = (VAPictureHEVC){.picture_id = ref, .pic_order_cnt = (int)frame - 1};
        slice.ref_pic_list0[0] = picture.reference_frames[0];
    }
    struct {
        VAEncMiscParameterType type;
        VAEncMiscParameterFrameRate value;
    } misc = {VAEncMiscParameterTypeFrameRate, {.framerate = rate}};
    VABufferID params[8];
    unsigned count = 0;
    if (g.vui != vui_inherit)
        VA(vaCreateBuffer(va, context, VAEncSequenceParameterBufferType, sizeof(sequence), 1, &sequence, &params[count++]));
    VA(vaCreateBuffer(va, context, VAEncPictureParameterBufferType, sizeof(picture), 1, &picture, &params[count++]));
    VA(vaCreateBuffer(va, context, VAEncSliceParameterBufferType, sizeof(slice), 1, &slice, &params[count++]));
    VA(vaCreateBuffer(va, context, VAEncMiscParameterBufferType, sizeof(misc), 1, &misc, &params[count++]));
    if (rate_update && frame != 1) {
        struct {
            VAEncMiscParameterType type;
            VAEncMiscParameterRateControl value;
        } rc = {VAEncMiscParameterTypeRateControl, {
            .bits_per_second = frame ? 350000 : 250000, .target_percentage = 100,
        }};
        if (g.cu16) {
            rc.value.bits_per_second = 750000;
            rc.value.target_percentage = 66;
        }
        rc.value.rc_flags.bits.reset = frame == 3;
        struct {
            VAEncMiscParameterType type;
            VAEncMiscParameterHRD value;
        } hrd = {VAEncMiscParameterTypeHRD, {
            .buffer_size = g.cu16 ? 1500000 : frame ? 700000 : 500000,
            .initial_buffer_fullness = g.cu16 ? 150000 : frame ? 70000 : 50000,
        }};
        VA(vaCreateBuffer(va, context, VAEncMiscParameterBufferType, sizeof(rc), 1, &rc, &params[count++]));
        VA(vaCreateBuffer(va, context, VAEncMiscParameterBufferType, sizeof(hrd), 1, &hrd, &params[count++]));
    }
    if (g.prefix != prefix_none) {
        unsigned char raw[] = {0, 0, 1, 70, 1, 16, 0, 0, 0, 1, 78, 1, 144, 4, 3, 232, 1, 144, 128};
        if (frame && g.prefix != prefix_wrong_aud)
            raw[5] = 48;
        const unsigned offset = g.prefix == prefix_legacy ? 6 : 0;
        const unsigned size = sizeof(raw) - offset;
        VAEncPackedHeaderParameterBuffer meta = {
            .type = g.prefix == prefix_legacy ? 0x80000001U : VAEncPackedHeaderRawData,
            .bit_length = size * 8, .has_emulation_bytes = 1,
        };
        VA(vaCreateBuffer(va, context, VAEncPackedHeaderParameterBufferType, sizeof(meta), 1, &meta, &params[count++]));
        if (g.prefix != prefix_missing_data)
            VA(vaCreateBuffer(va, context, VAEncPackedHeaderDataBufferType, size, 1, raw + offset, &params[count++]));
    }
    VA(vaBeginPicture(va, context, source));
    VA(vaRenderPicture(va, context, params, count));
    const VAStatus result = vaEndPicture(va, context);
    for (unsigned i = 0; i < count; ++i)
        VA(vaDestroyBuffer(va, params[i]));
    return result;
}

static unsigned noise_sample(uint32_t *state, unsigned mask)
{
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state & mask;
}

static void fill_444(unsigned char *data, const VAImage *image, struct geometry g, unsigned frame)
{
    uint32_t seed = 0x44a7fcc5U ^ frame;
    const unsigned mask = (1U << g.depth) - 1;
    for (unsigned y = 0; y < g.height; ++y)
        for (unsigned x = 0; x < g.width; ++x) {
            const unsigned marker = x > 32 + frame * 4 && x < 96 + frame * 4 && y < 96;
            unsigned luma = 80 + 30 * marker;
            unsigned cb = 80 + (x + y) % 61;
            unsigned cr = 146 + (2 * x + y) % 49;
            if (g.depth == 10) {
                luma = 4 * luma + (x + y) % 4;
                cb = 4 * cb + (x + 2 * y) % 4;
                cr = 4 * cr + (2 * x + y) % 4;
            }
            if (g.lossless && frame >= 2) {
                luma = noise_sample(&seed, mask);
                cb = noise_sample(&seed, mask);
                cr = noise_sample(&seed, mask);
            }
            if (g.depth == 8) {
                data[y * image->pitches[0] + x] = luma;
                data[image->offsets[1] + y * image->pitches[1] + x] = cb;
                data[image->offsets[2] + y * image->pitches[2] + x] = cr;
            } else {
                const uint32_t packed = cb | (luma << 10) | (cr << 20) | (3U << 30);
                memcpy(data + y * image->pitches[0] + 4 * x, &packed, 4);
            }
        }
}

static void write_444(FILE *raw, const unsigned char *data, const VAImage *image, struct geometry g)
{
    if (g.depth == 8) {
        CHECK(image->num_planes == 3);
        for (unsigned plane = 0; plane < 3; ++plane)
            for (unsigned row = 0; row < g.height; ++row)
                CHECK(fwrite(data + image->offsets[plane] + row * image->pitches[plane],
                             1, g.width, raw) == g.width);
    } else {
        static const unsigned shifts[] = {10, 0, 20};
        CHECK(image->num_planes == 1);
        for (unsigned plane = 0; plane < 3; ++plane)
            for (unsigned row = 0; row < g.height; ++row)
                for (unsigned x = 0; x < g.width; ++x) {
                    uint32_t packed;
                    memcpy(&packed, data + row * image->pitches[0] + 4 * x, 4);
                    const uint16_t value = (packed >> shifts[plane]) & 1023;
                    CHECK((packed >> 30) == 3);
                    CHECK(fwrite(&value, 2, 1, raw) == 1);
                }
    }
}

static int projection_matches(VADisplay va, VASurfaceID surface, VAImage image, struct geometry g,
                              const VADRMPRIMESurfaceDescriptor *desc)
{
    const int fd = desc->objects[0].fd;
    const size_t size = desc->objects[0].size;
    VA(vaGetImage(va, surface, 0, 0, g.coded_width, g.coded_height, image.image_id));
    void *reference;
    VA(vaMapBuffer(va, image.buf, &reference));
    const unsigned char *map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
    const unsigned bytes = g.coded_width * (g.depth == 10 ? 2 : 1);
    int matches = 1;
    for (unsigned plane = 0; plane < 2; ++plane) {
        const unsigned rows = g.coded_height >> plane;
        const unsigned pitch = desc->layers[0].pitch[plane];
        const unsigned offset = desc->layers[0].offset[plane];
        CHECK(pitch >= bytes && offset + (rows - 1) * pitch + bytes <= size);
        for (unsigned row = 0; row < rows; ++row) {
            const unsigned char *expected = (const unsigned char *)reference + image.offsets[plane] + row * image.pitches[plane];
            matches &= memcmp(expected, map + offset + row * pitch, bytes) == 0;
        }
    }
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
    CHECK(munmap((void *)map, size) == 0);
    VA(vaUnmapBuffer(va, image.buf));
    return matches;
}

static void check_projection(VADisplay va, VAProfile profile, VASurfaceID source, VASurfaceID recon[frames],
                             VAImage image, struct geometry g)
{
    const unsigned memory = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    const unsigned flags = VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS;
    VADRMPRIMESurfaceDescriptor exported, again;
    CHECK(vaExportSurfaceHandle(va, recon[0], memory, VA_EXPORT_SURFACE_WRITE_ONLY, &again) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    VA(vaExportSurfaceHandle(va, recon[0], memory, flags, &exported));
    CHECK(exported.num_objects == 1 && exported.num_layers == 1 && exported.layers[0].num_planes == 2);
    CHECK(exported.width == g.coded_width && exported.height == g.coded_height && exported.fourcc == image.format.fourcc);

    // Use two independent IDR submissions and retain the tiled-only control.
    VAConfigAttrib rc = {.type = VAConfigAttribRateControl, .value = VA_RC_CQP};
    VAConfigID cfg;
    VA(vaCreateConfig(va, profile, VAEntrypointEncSlice, &rc, 1, &cfg));
    const VASurfaceID targets[] = {recon[3], recon[0]};
    for (unsigned i = 0; i < 2; ++i) {
        VAContextID ctx;
        VABufferID coded;
        VASurfaceID target = targets[i];
        VA(vaCreateContext(va, cfg, g.coded_width, g.coded_height, VA_PROGRESSIVE, &target, 1, &ctx));
        VA(vaCreateBuffer(va, ctx, VAEncCodedBufferType, 3 * g.coded_width * g.coded_height + 65536, 1, NULL, &coded));
        VA(submit(va, ctx, source, target, VA_INVALID_SURFACE, coded, 0, g, 120, 0, 24, 0));
        VA(vaSyncBuffer(va, coded, VA_TIMEOUT_INFINITE));
        VA(vaSyncSurface(va, target));
        VA(vaDestroyBuffer(va, coded));
        VA(vaDestroyContext(va, ctx));
        CHECK(projection_matches(va, recon[3], image, g, &exported) == (i == 1));
    }
    VA(vaDestroyConfig(va, cfg));
    VA(vaExportSurfaceHandle(va, recon[0], memory, flags, &again));
    struct stat first, second;
    CHECK(fstat(exported.objects[0].fd, &first) == 0 && fstat(again.objects[0].fd, &second) == 0);
    CHECK(first.st_dev == second.st_dev && first.st_ino == second.st_ino);
    close(again.objects[0].fd);
    close(exported.objects[0].fd);
    printf("HEVC %u-bit reconstruction updated the original DMA-BUF byte for byte.\n", g.depth);
}

static void write_prime_reconstruction(FILE *raw, const VADRMPRIMESurfaceDescriptor *desc, struct geometry g)
{
    const unsigned bytes = g.coded_width * (g.depth == 10 ? 2 : 1);
    for (unsigned plane = 0; plane < 2; ++plane) {
        const unsigned object = desc->layers[0].object_index[plane];
        const int fd = desc->objects[object].fd;
        const unsigned offset = desc->layers[0].offset[plane];
        const unsigned pitch = desc->layers[0].pitch[plane];
        const unsigned rows = g.coded_height >> plane;
        const size_t size = desc->objects[object].size;
        const uint64_t modifier = desc->objects[object].drm_format_modifier;
        const int tiled = modifier != DRM_FORMAT_MOD_LINEAR;
        CHECK(pitch >= bytes);
        if (tiled) {
            CHECK(modifier == DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 0, 0xfe, 2));
            CHECK(offset + pitch * (size_t)((rows + 31) & ~31U) <= size);
        } else {
            CHECK(offset + (rows - 1) * (size_t)pitch + bytes <= size);
        }
        const unsigned char *map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
        CHECK(map != MAP_FAILED);
        struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
        CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
        unsigned char *line = tiled ? malloc(bytes) : NULL;
        CHECK(!tiled || line);
        for (unsigned row = 0; row < rows; ++row) {
            const unsigned char *data = map + offset + row * (size_t)pitch;
            if (tiled) {
                for (unsigned x = 0; x < bytes; ++x)
                    line[x] = map[offset + prime_fixture_tiled_byte(x, row, pitch, modifier & 15)];
                data = line;
            }
            CHECK(fwrite(data, 1, bytes, raw) == bytes);
        }
        free(line);
        sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
        CHECK(munmap((void *)map, size) == 0);
    }
}

int main(int argc, char **argv)
{
    const int vui_rate = argc == 6 && !strcmp(argv[5], "--vui-rate");
    const int vui_zero_sar = argc == 6 && !strcmp(argv[5], "--vui-zero-sar");
    const int packed_legacy = argc == 6 && !strcmp(argv[5], "--packed-legacy-sei");
    const int packed = packed_legacy || (argc == 6 && !strcmp(argv[5], "--packed-prefix"));
    const int cu16_switch = argc == 6 && !strcmp(argv[5], "--cu16-switch");
    const int cqp_transition = argc == 6 && !strcmp(argv[5], "--cu16-cqp-transition");
    const int lossless_switch = argc == 7 && !strcmp(argv[5], "--lossless-switch");
    const int lossless = lossless_switch || ((argc == 7 || argc == 9) && !strcmp(argv[5], "--lossless"));
    const int cu16_cqp = lossless || cqp_transition || ((argc == 6 || argc == 8) && !strcmp(argv[5], "--cu16-cqp"));
    const int cu16 = cu16_cqp || cu16_switch || ((argc == 6 || argc == 8) && !strcmp(argv[5], "--cu16"));
    const int cu16_vbr = cu16 && !cu16_cqp;
    const int update = cu16_vbr || vui_rate || (argc == 6 && !strcmp(argv[5], "--rate-reset"));
    const int vui = vui_rate || vui_zero_sar || (argc == 6 && !strcmp(argv[5], "--vui"));
    const int fractional = argc == 6 && !strcmp(argv[5], "--fractional");
    const int cropped_target = argc == 8 && !strcmp(argv[5], "--prime-split-cropped-target");
    const int split = cropped_target || (argc == 6 && !strcmp(argv[5], "--prime-split"));
    const int tiled = argc == 6 && !strcmp(argv[5], "--prime-tiled");
    const int prime = split || tiled || (argc == 6 && !strcmp(argv[5], "--prime"));
    const int prime_recon = argc == 6 && !strcmp(argv[5], "--prime-recon");
    const int split_target = cropped_target || (argc == 6 && !strcmp(argv[5], "--prime-split-target"));
    const int tiled_target = argc == 6 && !strcmp(argv[5], "--prime-tiled-target");
    const int prime_target = split_target || tiled_target || (argc == 6 && !strcmp(argv[5], "--prime-target"));
    CHECK(argc == 5 || argc == 7 || fractional || update || prime || prime_recon || prime_target || vui || packed || cu16);
    const unsigned full = !strcmp(argv[2], "444") || !strcmp(argv[2], "444-10");
    const unsigned depth = full ? (!strcmp(argv[2], "444-10") ? 10 : 8) : atoi(argv[2]);
    CHECK((depth == 8 || depth == 10) && (!(prime || prime_recon || prime_target) || !full));
    CHECK((!vui_zero_sar && !cropped_target) || depth == 10);
    CHECK((!cu16_vbr || !full) && (!lossless || full));
    const unsigned width = argc == 9 ? atoi(argv[7]) : argc == 8 ? atoi(argv[6]) : argc == 7 && !lossless ? atoi(argv[5]) : 320;
    const unsigned height = argc == 9 ? atoi(argv[8]) : argc == 8 ? atoi(argv[7]) : argc == 7 && !lossless ? atoi(argv[6]) : 240;
    CHECK(!cropped_target || height % 8);
    const unsigned coded_width = (width + 31) & ~31U, coded_height = (height + 31) & ~31U;
    const struct geometry g = {width, height, coded_width, coded_height, depth, full, vui_none, prefix_none, cu16, cu16_cqp, cqp_transition, frames, lossless, 0, 0};
    const unsigned sample = depth == 10 ? 2 : 1;
    const unsigned rate = fractional ? (1001U << 16) | 30000U : 24U;
    const unsigned rt = full ? (depth == 10 ? VA_RT_FORMAT_YUV444_10 : VA_RT_FORMAT_YUV444)
                             : (depth == 10 ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420);
    const VAProfile profile = full ? (depth == 10 ? VAProfileHEVCMain444_10 : VAProfileHEVCMain444)
                                   : (depth == 10 ? VAProfileHEVCMain10 : VAProfileHEVCMain);
    VAImageFormat format = {.fourcc = full ? (depth == 10 ? VA_FOURCC_Y410 : VA_FOURCC_444P)
                                           : (depth == 10 ? VA_FOURCC_P010 : VA_FOURCC_NV12)};
    const int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    VADisplay va = vaGetDisplayDRM(fd);
    int major, minor;
    VA(vaInitialize(va, &major, &minor));
    VAConfigAttrib config[] = {
        {.type = VAConfigAttribRateControl, .value = cu16_vbr ? VA_RC_VBR : update ? VA_RC_CBR : VA_RC_CQP},
        {.type = VAConfigAttribEncPackedHeaders, .value = VA_ENC_PACKED_HEADER_MISC},
    };
    VAConfigID cfg;
    VA(vaCreateConfig(va, profile, VAEntrypointEncSlice, config, packed ? 2 : 1, &cfg));
    if (full) {
        VAEntrypoint entries[8];
        int count;
        VA(vaQueryConfigEntrypoints(va, profile, entries, &count));
        int encode_entrypoint = 0;
        for (int i = 0; i < count; ++i)
            encode_entrypoint |= entries[i] == VAEntrypointEncSlice;
        CHECK(encode_entrypoint);
        VASurfaceAttrib attrs[8];
        unsigned num_attrs = 8, matches = 0;
        VA(vaQuerySurfaceAttributes(va, cfg, attrs, &num_attrs));
        for (unsigned i = 0; i < num_attrs; ++i)
            if (attrs[i].type == VASurfaceAttribPixelFormat) {
                CHECK((unsigned)attrs[i].value.value.i == format.fourcc);
                ++matches;
            }
        CHECK(matches == 1);
    }
    VASurfaceID source, recon[frames];
    if (prime) {
        VADRMPRIMESurfaceDescriptor input = tiled ? prime_fixture_tiled(va, rt, width, height)
            : split ? prime_fixture_split(va, rt, width, height) : prime_fixture_object(va, rt, width, height);
        VA(prime_fixture_import(va, rt, &input, &source));
        for (unsigned i = 0; i < input.num_objects; ++i)
            close(input.objects[i].fd);
    } else {
        VA(vaCreateSurfaces(va, rt, width, height, &source, 1, NULL, 0));
    }
    VADRMPRIMESurfaceDescriptor targets[frames];
    if (prime_target) {
        for (unsigned i = 0; i < frames; ++i) {
            targets[i] = tiled_target ? prime_fixture_tiled(va, rt, coded_width, coded_height)
                : cropped_target ? prime_fixture_split(va, rt, width, height)
                : split_target ? prime_fixture_split(va, rt, coded_width, coded_height)
                               : prime_fixture_object(va, rt, coded_width, coded_height);
            VA(prime_fixture_import(va, rt, &targets[i], &recon[i]));
        }
    } else {
        VA(vaCreateSurfaces(va, rt, coded_width, coded_height, recon, frames, NULL, 0));
    }
    VAContextID ctx;
    // Cropped PRIME targets only have the visible extent. Lossless targets
    // are supplied by each picture rather than registered with the context.
    const int visible_context = lossless || cropped_target;
    VA(vaCreateContext(va, cfg, visible_context ? width : coded_width, visible_context ? height : coded_height,
                       VA_PROGRESSIVE, lossless ? NULL : recon, lossless ? 0 : frames, &ctx));
    VA(vaDestroyConfig(va, cfg));

    VAImage input, output;
    VA(vaCreateImage(va, &format, width, height, &input));
    VA(vaCreateImage(va, &format, coded_width, coded_height, &output));
    VABufferID coded[frames];
    for (unsigned i = 0; i < frames; ++i)
        VA(vaCreateBuffer(va, ctx, VAEncCodedBufferType, (lossless ? 6U : 3U) * coded_width * coded_height + 65536, 1, NULL, &coded[i]));
    CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], 0, g, 30, 0, 24, update) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], 0, g, 60, 0, 60, update) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], 0, g, 60, 1, 24, update) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    if (vui) {
        struct geometry invalid = g;
        invalid.vui = vui_bad_sar;
        CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], 0, invalid, 120, 0, rate, update) ==
              VA_STATUS_ERROR_INVALID_PARAMETER);
        invalid.vui = vui_bad_timing;
        CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], 0, invalid, 120, 0, rate, update) ==
              VA_STATUS_ERROR_INVALID_PARAMETER);
        invalid.vui = vui_extended;
        invalid.vui_restriction = 2;
        CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], 0, invalid, 120, 0, rate, update) ==
              VA_STATUS_ERROR_INVALID_PARAMETER);
    }
    if (packed) {
        struct geometry incomplete = g;
        incomplete.prefix = prefix_missing_data;
        CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], 0, incomplete, 120, 0, rate, update) ==
              VA_STATUS_ERROR_INVALID_PARAMETER);
    }
    if (lossless) {
        struct geometry invalid = g;
        invalid.lossless_qp_offset = 1;
        CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], 0, invalid, 120, 0, rate, update) ==
              VA_STATUS_ERROR_INVALID_PARAMETER);
    }
    CHECK(vaSyncBuffer(va, coded[0], 0) == VA_STATUS_ERROR_INVALID_BUFFER);
    FILE *input_pixels = lossless ? fopen(argv[6], "wb") : NULL;
    CHECK(!lossless || input_pixels);
    for (unsigned frame = 0; frame < frames; ++frame) {
        void *mapped;
        VA(vaMapBuffer(va, input.buf, &mapped));
        unsigned char *data = mapped;
        if (full) {
            fill_444(data, &input, g, frame);
            if (input_pixels)
                write_444(input_pixels, data, &input, g);
        } else {
            for (unsigned y = 0; y < height * 3 / 2; ++y)
                for (unsigned x = 0; x < width; ++x) {
                    const unsigned base = y < height ? 80 : (x % 2 ? 160 : 120);
                    const unsigned marker = x > 32 + frame * 4 && x < 96 + frame * 4 && y < 96;
                    unsigned value = depth == 10 ? ((base * 4 + (x + y) % 4 + 120 * marker) << 6)
                                                 : base + 30 * marker;
                    if (vui_zero_sar && y >= height)
                        value = 512U << 6;
                    const unsigned i = (y * width + x) * sample;
                    data[i] = value;
                    if (sample == 2)
                        data[i + 1] = value >> 8;
                }
        }
        VA(vaUnmapBuffer(va, input.buf));
        VA(vaPutImage(va, source, input.image_id, 0, 0, width, height, 0, 0, width, height));
        struct geometry active = g;
        const unsigned poc = vui || cu16_switch || cqp_transition || lossless_switch ? frame % 2 : frame;
        const VASurfaceID reference = poc ? recon[frame - 1] : VA_INVALID_SURFACE;
        if (vui) {
            active.vui = frame < 2 ? (vui_zero_sar ? vui_unspecified : vui_extended) : vui_table;
            active.vui_restriction = frame < 2;
            if (frame == 1) {
                struct geometry changed = active;
                changed.vui_restriction = 0;
                CHECK(submit(va, ctx, source, recon[frame], reference, coded[frame], poc,
                             changed, 120, 0, rate, update) == VA_STATUS_ERROR_INVALID_PARAMETER);
                CHECK(vaSyncBuffer(va, coded[frame], 0) == VA_STATUS_ERROR_INVALID_BUFFER);
                changed.vui = vui_table;
                CHECK(submit(va, ctx, source, recon[frame], reference, coded[frame], poc,
                             changed, 120, 0, rate, update) == VA_STATUS_ERROR_INVALID_PARAMETER);
                CHECK(vaSyncBuffer(va, coded[frame], 0) == VA_STATUS_ERROR_INVALID_BUFFER);
                active.vui = vui_inherit;
            }
        }
        if (cu16_switch && frame >= 2)
            active.cu16 = 0;
        if (lossless_switch && frame >= 2)
            active.lossless = 0;
        if (cqp_transition) {
            if (frame >= 2) {
                active.intra_period = 8;
            } else if (frame == 1) {
                struct geometry changed = active;
                changed.intra_period = 8;
                CHECK(submit(va, ctx, source, recon[frame], reference, coded[frame], poc, changed, 120, 0, rate, update) ==
                      VA_STATUS_ERROR_INVALID_PARAMETER);
                CHECK(vaSyncBuffer(va, coded[frame], 0) == VA_STATUS_ERROR_INVALID_BUFFER);
            }
        }
        if (cu16 && frame == 1) {
            struct geometry changed = g;
            if (lossless)
                changed.lossless = 0;
            else
                changed.cu16 = 0;
            CHECK(submit(va, ctx, source, recon[frame], reference, coded[frame], poc, changed, 120, 0, rate, update) ==
                  VA_STATUS_ERROR_INVALID_PARAMETER);
            CHECK(vaSyncBuffer(va, coded[frame], 0) == VA_STATUS_ERROR_INVALID_BUFFER);
        }
        if (packed && frame == 1) {
            struct geometry changed = g;
            changed.prefix = prefix_wrong_aud;
            CHECK(submit(va, ctx, source, recon[frame], reference, coded[frame], poc, changed, 120, 0, rate, update) ==
                  VA_STATUS_ERROR_INVALID_PARAMETER);
            CHECK(vaSyncBuffer(va, coded[frame], 0) == VA_STATUS_ERROR_INVALID_BUFFER);
        }
        if (packed && frame % 2 == 0)
            active.prefix = packed_legacy ? prefix_legacy : prefix_valid;
        VA(submit(va, ctx, source, recon[frame], reference, coded[frame], poc, active, 120, 0, rate, update));
    }
    if (input_pixels)
        CHECK(fclose(input_pixels) == 0);
    VA(vaDestroyContext(va, ctx));

    FILE *encoded = fopen(argv[3], "wb"), *raw = fopen(argv[4], "wb");
    CHECK(encoded && raw);
    for (unsigned frame = 0; frame < frames; ++frame) {
        void *mapped;
        VA(vaSyncBuffer(va, coded[frame], VA_TIMEOUT_INFINITE));
        VA(vaMapBuffer(va, coded[frame], &mapped));
        const VACodedBufferSegment *segment = mapped;
        CHECK(segment->size && !segment->next);
        if (lossless && (!lossless_switch || frame < 2))
            CHECK(!(segment->status & VA_CODED_BUF_STATUS_PICTURE_AVE_QP_MASK));
        CHECK(fwrite(segment->buf, 1, segment->size, encoded) == segment->size);
        VA(vaUnmapBuffer(va, coded[frame]));
        VA(vaDestroyBuffer(va, coded[frame]));
        if (prime_target) {
            VA(vaSyncSurface(va, recon[frame]));
            struct geometry projected = g;
            if (cropped_target) {
                projected.coded_width = width;
                projected.coded_height = height;
            }
            write_prime_reconstruction(raw, &targets[frame], projected);
            for (unsigned i = 0; i < targets[frame].num_objects; ++i)
                close(targets[frame].objects[i].fd);
            continue;
        }
        VA(vaGetImage(va, recon[frame], 0, 0, coded_width, coded_height, output.image_id));
        VA(vaMapBuffer(va, output.buf, &mapped));
        if (full) {
            write_444(raw, mapped, &output, g);
        } else {
            const unsigned row_bytes = coded_width * sample;
            const unsigned char *data = mapped;
            CHECK(output.num_planes == 2);
            for (unsigned plane = 0; plane < 2; ++plane) {
                CHECK(output.pitches[plane] >= row_bytes);
                for (unsigned row = 0; row < (coded_height >> plane); ++row)
                    CHECK(fwrite(data + output.offsets[plane] + row * output.pitches[plane],
                                 1, row_bytes, raw) == row_bytes);
            }
        }
        VA(vaUnmapBuffer(va, output.buf));
    }
    CHECK(fclose(encoded) == 0 && fclose(raw) == 0);
    if (prime_recon)
        check_projection(va, profile, source, recon, output, g);
    VA(vaDestroySurfaces(va, &source, 1));
    VA(vaDestroySurfaces(va, recon, frames));
    VA(vaDestroyImage(va, input.image_id));
    VA(vaDestroyImage(va, output.image_id));
    VA(vaTerminate(va));
    close(fd);
    return 0;
}
