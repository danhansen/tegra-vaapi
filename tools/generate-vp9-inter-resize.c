#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vpx/vp8cx.h>

enum { frames_per_size = 8, frame_count = 3 * frames_per_size };

static void check(vpx_codec_err_t error, vpx_codec_ctx_t *encoder)
{
    if (error != VPX_CODEC_OK) {
        const char *detail = vpx_codec_error_detail(encoder);
        fprintf(stderr, "libvpx: %s%s%s\n", vpx_codec_err_to_string(error),
                detail ? ": " : "", detail ? detail : "");
        exit(EXIT_FAILURE);
    }
}

static void write_le(unsigned long long value, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        if (putchar(value & 255) == EOF)
            exit(EXIT_FAILURE);
        value >>= 8;
    }
}

static void draw(vpx_image_t *image, unsigned frame, unsigned depth)
{
    for (unsigned plane = 0; plane < 3; ++plane) {
        const unsigned width = image->d_w >> (plane != 0);
        const unsigned height = image->d_h >> (plane != 0);
        for (unsigned y = 0; y < height; ++y) {
            uint8_t *row = image->planes[plane] + y * image->stride[plane];
            for (unsigned x = 0; x < width; ++x) {
                const unsigned xx = 256 * x / width;
                const unsigned yy = 256 * y / height;
                const unsigned value = 16 + ((xx + frame + 32 * ((xx / 24 + yy / 30 + plane) & 1)
                                              + plane * yy / 4) % 208);
                if (depth == 8)
                    row[x] = value;
                else
                    ((uint16_t *)row)[x] = (value << (depth - 8)) + ((x + y) & ((1U << (depth - 8)) - 1));
            }
        }
    }
}

static void apply_roi(vpx_codec_ctx_t *encoder, unsigned width, unsigned height)
{
    vpx_roi_map_t roi = {.enabled = 1, .rows = (height + 7) / 8, .cols = (width + 7) / 8};
    roi.delta_q[1] = -12;
    roi.delta_lf[1] = -4;
    for (unsigned i = 0; i < 8; ++i)
        roi.ref_frame[i] = -1;
    roi.roi_map = malloc(roi.rows * roi.cols);
    if (!roi.roi_map)
        exit(EXIT_FAILURE);
    for (unsigned y = 0; y < roi.rows; ++y)
        for (unsigned x = 0; x < roi.cols; ++x)
            roi.roi_map[y * roi.cols + x] = (x < roi.cols / 2) ^ (y < roi.rows / 2);
    check(vpx_codec_control(encoder, VP9E_SET_ROI_MAP, &roi), encoder);
    free(roi.roi_map);
}

int main(int argc, char **argv)
{
    if (argc > 4 || (argc >= 2 && strcmp(argv[1], "8") &&
                     strcmp(argv[1], "10") && strcmp(argv[1], "12")) ||
        (argc >= 3 && strcmp(argv[2], "plain") && strcmp(argv[2], "roi")) ||
        (argc == 4 && strcmp(argv[3], "uhd") && strcmp(argv[3], "grow"))) {
        fprintf(stderr, "usage: %s [8|10|12 [plain|roi [uhd|grow]]] > output.ivf\n", argv[0]);
        return EXIT_FAILURE;
    }
    const unsigned depth = argc >= 2 ? (unsigned)atoi(argv[1]) : 8;
    const int roi = argc >= 3 && !strcmp(argv[2], "roi");
    const int uhd = argc == 4;
    const int grow = uhd && !strcmp(argv[3], "grow");
    const unsigned large_width = uhd ? 3840 : 1280, large_height = uhd ? 2160 : 720;
    const unsigned small_width = uhd ? 1920 : 854, small_height = uhd ? 1080 : 480;
    vpx_codec_ctx_t encoder = {0};
    vpx_codec_enc_cfg_t config;
    vpx_codec_iface_t *codec = vpx_codec_vp9_cx();
    check(vpx_codec_enc_config_default(codec, &config, 0), &encoder);
    config.g_w = large_width;
    config.g_h = large_height;
    config.g_profile = depth == 8 ? 0 : 2;
    config.g_input_bit_depth = depth;
    config.g_bit_depth = (vpx_bit_depth_t)depth;
    config.g_timebase = (vpx_rational_t){1, 24};
    config.g_threads = 1;
    config.g_lag_in_frames = 0;
    config.kf_mode = VPX_KF_DISABLED;
    config.rc_end_usage = VPX_CBR;
    config.rc_target_bitrate = uhd ? 6000 : 1500;
    check(vpx_codec_enc_init(&encoder, codec, &config, depth == 8 ? 0 : VPX_CODEC_USE_HIGHBITDEPTH), &encoder);
    check(vpx_codec_control(&encoder, VP8E_SET_CPUUSED, 6), &encoder);
    check(vpx_codec_control(&encoder, VP9E_SET_AQ_MODE, 0), &encoder);

    if (fwrite("DKIF\0\0\x20\0VP90", 1, 12, stdout) != 12)
        return EXIT_FAILURE;
    write_le(grow ? small_width : large_width, 2);
    write_le(grow ? small_height : large_height, 2);
    write_le(24, 4);
    write_le(1, 4);
    write_le(frame_count, 4);
    write_le(0, 4);
    vpx_image_t image;
    for (unsigned frame = 0; frame < frame_count; ++frame) {
        if (frame % frames_per_size == 0) {
            const int smaller = (frame == frames_per_size) != grow;
            config.g_w = smaller ? small_width : large_width;
            config.g_h = smaller ? small_height : large_height;
            check(vpx_codec_enc_config_set(&encoder, &config), &encoder);
            check(vpx_codec_control(&encoder, VP9E_SET_TILE_COLUMNS, 1 + uhd + !smaller), &encoder);
            const vpx_img_fmt_t format = depth == 8 ? VPX_IMG_FMT_I420 : VPX_IMG_FMT_I42016;
            if (!vpx_img_alloc(&image, format, config.g_w, config.g_h, 32))
                return EXIT_FAILURE;
        }
        if (roi)
            apply_roi(&encoder, config.g_w, config.g_h);
        draw(&image, frame, depth);
        check(vpx_codec_encode(&encoder, &image, frame, 1, 0, VPX_DL_REALTIME), &encoder);
        const vpx_codec_cx_pkt_t *packet;
        vpx_codec_iter_t iter = NULL;
        unsigned packets = 0;
        while ((packet = vpx_codec_get_cx_data(&encoder, &iter))) {
            if (packet->kind != VPX_CODEC_CX_FRAME_PKT)
                continue;
            if (packet->data.frame.pts != frame ||
                packet->data.frame.width[0] != config.g_w ||
                packet->data.frame.height[0] != config.g_h ||
                ((packet->data.frame.flags & VPX_FRAME_IS_KEY) != 0) != (frame == 0)) {
                fprintf(stderr, "unexpected packet or keyframe at %u\n", frame);
                return EXIT_FAILURE;
            }
            write_le(packet->data.frame.sz, 4);
            write_le(frame, 8);
            if (fwrite(packet->data.frame.buf, 1, packet->data.frame.sz, stdout) != packet->data.frame.sz)
                return EXIT_FAILURE;
            ++packets;
        }
        if (packets != 1) {
            fprintf(stderr, "expected exactly one packet at %u\n", frame);
            return EXIT_FAILURE;
        }
        if (frame % frames_per_size == frames_per_size - 1)
            vpx_img_free(&image);
    }
    check(vpx_codec_destroy(&encoder), &encoder);
    return fflush(stdout) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
