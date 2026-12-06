// Validate public HEVC encode, coded buffers, and late coded reconstruction reads.
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_hevc.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define VA(x) do { VAStatus s_ = (x); if (s_ != VA_STATUS_SUCCESS) { \
    fprintf(stderr, "%s: %s\n", #x, vaErrorStr(s_)); exit(1); } } while (0)

#include "va_prime_fixture.h"

enum { frames = 4 };

struct geometry {
    unsigned width, height, coded_width, coded_height;
    unsigned depth, full_chroma;
};

static VAStatus submit(VADisplay va, VAContextID context, VASurfaceID source, VASurfaceID recon,
                       VASurfaceID ref, VABufferID coded, unsigned frame, struct geometry g,
                       unsigned level, unsigned tier, unsigned rate, int rate_update)
{
    VAEncSequenceParameterBufferHEVC sequence = {
        .general_profile_idc = g.full_chroma ? 4 : g.depth == 10 ? 2 : 1, .general_level_idc = level, .general_tier_flag = tier,
        .intra_period = frames, .intra_idr_period = frames, .ip_period = 1,
        .pic_width_in_luma_samples = g.coded_width, .pic_height_in_luma_samples = g.coded_height,
        .log2_diff_max_min_luma_coding_block_size = 2,
        .log2_diff_max_min_transform_block_size = 3,
        .max_transform_hierarchy_depth_inter = 3,
        .max_transform_hierarchy_depth_intra = 3,
    };
    sequence.seq_fields.bits.chroma_format_idc = g.full_chroma ? 3 : 1;
    sequence.seq_fields.bits.bit_depth_luma_minus8 = g.depth - 8;
    sequence.seq_fields.bits.bit_depth_chroma_minus8 = g.depth - 8;
    sequence.seq_fields.bits.amp_enabled_flag = 1;
    sequence.seq_fields.bits.sample_adaptive_offset_enabled_flag = 1;
    VAEncPictureParameterBufferHEVC picture = {
        .decoded_curr_pic = {.picture_id = recon, .pic_order_cnt = (int)frame},
        .coded_buf = coded, .pic_init_qp = 26, .nal_unit_type = frame ? 1 : 19,
        .collocated_ref_pic_index = 0xff,
    };
    picture.pic_fields.bits.idr_pic_flag = !frame;
    picture.pic_fields.bits.reference_pic_flag = 1;
    picture.pic_fields.bits.coding_type = frame ? 2 : 1;
    picture.pic_fields.bits.transform_skip_enabled_flag = 1;
    picture.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1;
    for (unsigned i = 0; i < 15; ++i)
        picture.reference_frames[i].picture_id = VA_INVALID_SURFACE;
    VAEncSliceParameterBufferHEVC slice = {
        .num_ctu_in_slice = g.coded_width / 32 * (g.coded_height / 32),
        .slice_type = frame ? 1 : 2, .slice_qp_delta = -9,
    };
    slice.slice_fields.bits.last_slice_of_pic_flag = 1;
    slice.slice_fields.bits.slice_sao_luma_flag = 1;
    slice.slice_fields.bits.slice_sao_chroma_flag = 1;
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
    VABufferID params[6];
    unsigned count = 4;
    VA(vaCreateBuffer(va, context, VAEncSequenceParameterBufferType, sizeof(sequence), 1, &sequence, &params[0]));
    VA(vaCreateBuffer(va, context, VAEncPictureParameterBufferType, sizeof(picture), 1, &picture, &params[1]));
    VA(vaCreateBuffer(va, context, VAEncSliceParameterBufferType, sizeof(slice), 1, &slice, &params[2]));
    VA(vaCreateBuffer(va, context, VAEncMiscParameterBufferType, sizeof(misc), 1, &misc, &params[3]));
    if (rate_update && frame != 1) {
        struct {
            VAEncMiscParameterType type;
            VAEncMiscParameterRateControl value;
        } rc = {VAEncMiscParameterTypeRateControl, {
            .bits_per_second = frame ? 350000 : 250000, .target_percentage = 100,
        }};
        rc.value.rc_flags.bits.reset = frame == 3;
        struct {
            VAEncMiscParameterType type;
            VAEncMiscParameterHRD value;
        } hrd = {VAEncMiscParameterTypeHRD, {
            .buffer_size = frame ? 700000 : 500000,
            .initial_buffer_fullness = frame ? 70000 : 50000,
        }};
        VA(vaCreateBuffer(va, context, VAEncMiscParameterBufferType, sizeof(rc), 1, &rc, &params[count++]));
        VA(vaCreateBuffer(va, context, VAEncMiscParameterBufferType, sizeof(hrd), 1, &hrd, &params[count++]));
    }
    VA(vaBeginPicture(va, context, source));
    VA(vaRenderPicture(va, context, params, count));
    const VAStatus result = vaEndPicture(va, context);
    for (unsigned i = 0; i < count; ++i)
        VA(vaDestroyBuffer(va, params[i]));
    return result;
}

static void fill_444(unsigned char *data, const VAImage *image, struct geometry g, unsigned frame)
{
    for (unsigned y = 0; y < g.height; ++y)
        for (unsigned x = 0; x < g.width; ++x) {
            const unsigned marker = x > 32 + frame * 4 && x < 96 + frame * 4 && y < 96;
            const unsigned luma = 80 + 30 * marker;
            const unsigned cb = 80 + (x + y) % 61;
            const unsigned cr = 146 + (2 * x + y) % 49;
            if (g.depth == 8) {
                data[y * image->pitches[0] + x] = luma;
                data[image->offsets[1] + y * image->pitches[1] + x] = cb;
                data[image->offsets[2] + y * image->pitches[2] + x] = cr;
            } else {
                const unsigned u10 = 4 * cb + (x + 2 * y) % 4;
                const unsigned y10 = 4 * luma + (x + y) % 4;
                const unsigned v10 = 4 * cr + (2 * x + y) % 4;
                const uint32_t packed = u10 | (y10 << 10) | (v10 << 20) | (3U << 30);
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

int main(int argc, char **argv)
{
    const int update = argc == 6 && !strcmp(argv[5], "--rate-reset");
    const int prime = argc == 6 && !strcmp(argv[5], "--prime");
    CHECK(argc == 5 || argc == 7 || update || prime);
    const unsigned full = !strcmp(argv[2], "444") || !strcmp(argv[2], "444-10");
    const unsigned depth = full ? (!strcmp(argv[2], "444-10") ? 10 : 8) : atoi(argv[2]);
    CHECK((depth == 8 || depth == 10) && (!(update || prime) || !full));
    const unsigned width = argc == 7 ? atoi(argv[5]) : 320;
    const unsigned height = argc == 7 ? atoi(argv[6]) : 240;
    const unsigned coded_width = (width + 31) & ~31U, coded_height = (height + 31) & ~31U;
    const struct geometry g = {width, height, coded_width, coded_height, depth, full};
    const unsigned sample = depth == 10 ? 2 : 1;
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
    VAConfigAttrib rc = {.type = VAConfigAttribRateControl, .value = update ? VA_RC_CBR : VA_RC_CQP};
    VAConfigID cfg;
    VA(vaCreateConfig(va, profile, VAEntrypointEncSlice, &rc, 1, &cfg));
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
        VADRMPRIMESurfaceDescriptor input = prime_fixture_object(va, rt, width, height);
        VA(prime_fixture_import(va, rt, &input, &source));
        close(input.objects[0].fd);
    } else {
        VA(vaCreateSurfaces(va, rt, width, height, &source, 1, NULL, 0));
    }
    VA(vaCreateSurfaces(va, rt, coded_width, coded_height, recon, frames, NULL, 0));
    VAContextID ctx;
    VA(vaCreateContext(va, cfg, coded_width, coded_height, VA_PROGRESSIVE, recon, frames, &ctx));
    VA(vaDestroyConfig(va, cfg));

    VAImage input, output;
    VA(vaCreateImage(va, &format, width, height, &input));
    VA(vaCreateImage(va, &format, coded_width, coded_height, &output));
    VABufferID coded[frames];
    for (unsigned i = 0; i < frames; ++i)
        VA(vaCreateBuffer(va, ctx, VAEncCodedBufferType, 3 * coded_width * coded_height + 65536, 1, NULL, &coded[i]));
    CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], 0, g, 30, 0, 24, update) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], 0, g, 60, 0, 60, update) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(submit(va, ctx, source, recon[0], VA_INVALID_SURFACE, coded[0], 0, g, 60, 1, 24, update) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(vaSyncBuffer(va, coded[0], 0) == VA_STATUS_ERROR_INVALID_BUFFER);
    for (unsigned frame = 0; frame < frames; ++frame) {
        void *mapped;
        VA(vaMapBuffer(va, input.buf, &mapped));
        unsigned char *data = mapped;
        if (full) {
            fill_444(data, &input, g, frame);
        } else {
            for (unsigned y = 0; y < height * 3 / 2; ++y)
                for (unsigned x = 0; x < width; ++x) {
                    const unsigned base = y < height ? 80 : (x % 2 ? 160 : 120);
                    const unsigned marker = x > 32 + frame * 4 && x < 96 + frame * 4 && y < 96;
                    const unsigned value = depth == 10 ? ((base * 4 + (x + y) % 4 + 120 * marker) << 6)
                                                       : base + 30 * marker;
                    const unsigned i = (y * width + x) * sample;
                    data[i] = value;
                    if (sample == 2)
                        data[i + 1] = value >> 8;
                }
        }
        VA(vaUnmapBuffer(va, input.buf));
        VA(vaPutImage(va, source, input.image_id, 0, 0, width, height, 0, 0, width, height));
        VA(submit(va, ctx, source, recon[frame], frame ? recon[frame - 1] : VA_INVALID_SURFACE,
                  coded[frame], frame, g, 120, 0, 24, update));
    }
    VA(vaDestroyContext(va, ctx));
    VA(vaDestroySurfaces(va, &source, 1));

    FILE *encoded = fopen(argv[3], "wb"), *raw = fopen(argv[4], "wb");
    CHECK(encoded && raw);
    for (unsigned frame = 0; frame < frames; ++frame) {
        void *mapped;
        VA(vaSyncBuffer(va, coded[frame], VA_TIMEOUT_INFINITE));
        VA(vaMapBuffer(va, coded[frame], &mapped));
        const VACodedBufferSegment *segment = mapped;
        CHECK(segment->size && !segment->next);
        CHECK(fwrite(segment->buf, 1, segment->size, encoded) == segment->size);
        VA(vaUnmapBuffer(va, coded[frame]));
        VA(vaDestroyBuffer(va, coded[frame]));
        VA(vaGetImage(va, recon[frame], 0, 0, coded_width, coded_height, output.image_id));
        VA(vaMapBuffer(va, output.buf, &mapped));
        if (full) {
            write_444(raw, mapped, &output, g);
        } else {
            CHECK(output.pitches[0] == width * sample && output.pitches[1] == width * sample);
            CHECK(output.offsets[1] == width * coded_height * sample);
            const unsigned bytes = width * coded_height * sample * 3 / 2;
            CHECK(fwrite(mapped, 1, bytes, raw) == bytes);
        }
        VA(vaUnmapBuffer(va, output.buf));
    }
    CHECK(fclose(encoded) == 0 && fclose(raw) == 0);
    VA(vaDestroySurfaces(va, recon, frames));
    VA(vaDestroyImage(va, input.image_id));
    VA(vaDestroyImage(va, output.image_id));
    VA(vaTerminate(va));
    close(fd);
    return 0;
}
