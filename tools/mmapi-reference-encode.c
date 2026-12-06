// Reference observation only. Run against the pinned nvmpi test image.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <nvmpi.h>

#define API(name) __typeof__(&name) name##_fn = dlsym(library, #name); \
                  if (!name##_fn) { fprintf(stderr, "%s\n", dlerror()); return 1; }

static unsigned extent(const char *text, unsigned limit)
{
    unsigned value = 0;
    for (const char *digit = text; *digit; ++digit) {
        if (*digit < '0' || *digit > '9')
            return 0;
        value = value * 10 + (unsigned)(*digit - '0');
        if (value > limit)
            return 0;
    }
    return value >= 16 && value % 2 == 0 ? value : 0;
}

int main(int argc, char **argv)
{
    if ((argc != 5 && argc != 7) || (strcmp(argv[1], "h264") && strcmp(argv[1], "h264high") && strcmp(argv[1], "h264baseline") &&
         strcmp(argv[1], "hevc") && strcmp(argv[1], "hevc10")) ||
        (strcmp(argv[4], "baseline") && strcmp(argv[4], "force"))) {
        fprintf(stderr, "usage: %s {h264|h264high|h264baseline|hevc|hevc10} INPUT OUTPUT {baseline|force} [WIDTH HEIGHT]\n", argv[0]);
        return 2;
    }
    const unsigned width = argc == 7 ? extent(argv[5], 1920) : 320;
    const unsigned height = argc == 7 ? extent(argv[6], 1088) : 240;
    if (!width || !height) {
        fprintf(stderr, "invalid reference encoder dimensions\n");
        return 2;
    }
    void *library = dlopen("libnvmpi.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) { fprintf(stderr, "%s\n", dlerror()); return 1; }
    API(nvmpi_create_encoder);
    API(nvmpi_encoder_put_frame);
    API(nvmpi_encoder_get_packet);
    API(nvmpi_encoder_qEmptyPacket);
    API(nvmpi_encoder_force_idr);
    API(nvmpi_encoder_close);

    enum { frame_count = 8, packet_count = 4 };
    int status = 1;
    const bool main10 = strcmp(argv[1], "hevc10") == 0;
    const bool hevc = main10 || strcmp(argv[1], "hevc") == 0;
    const bool baseline = strcmp(argv[1], "h264baseline") == 0;
    const bool high = strcmp(argv[1], "h264high") == 0;
    const bool force = strcmp(argv[4], "force") == 0;
    const size_t luma = width * height * (main10 ? 2 : 1);
    const size_t frame_size = luma * 3 / 2;
    const size_t packet_size = NVMPI_ENC_CHUNK_SIZE;
    unsigned char *pixels = malloc(frame_size);
    unsigned char *payloads = malloc(packet_count * packet_size);
    FILE *input = fopen(argv[2], "rb");
    FILE *output = fopen(argv[3], "wb");
    nvmpictx *encoder = NULL;
    if (!pixels || !payloads || !input || !output)
        goto finish;
    nvEncParam config = {
        .width = width, .height = height, .bitrate = 1000000,
        .codingType = hevc ? NV_VIDEO_CodingHEVC : NV_VIDEO_CodingH264,
        .pixFormat = main10 ? NV_PIX_P010 : NV_PIX_NV12,
        .profile = main10 ? NVMPI_HEVC_PROFILE_MAIN10 : hevc ? NVMPI_HEVC_PROFILE_MAIN : baseline ? 66 : high ? 100 : 77,
        .insert_spspps_idr = 1, .insert_vui = 1, .insert_aud = 1,
        .iframe_interval = frame_count, .idr_interval = frame_count,
        .fps_n = 24, .fps_d = 1, .capture_num = 10, .wait_timeout = 2000,
    };
    encoder = nvmpi_create_encoder_fn(&config);
    if (!encoder)
        goto finish;
    nvPacket packets[packet_count] = {0};
    for (size_t index = 0; index < packet_count; ++index) {
        packets[index].payload = payloads + index * packet_size;
        nvmpi_encoder_qEmptyPacket_fn(encoder, &packets[index]);
    }
    nvFrame frame = {
        .payload = {pixels, pixels + luma}, .payload_size = {luma, luma / 2},
        .linesize = {width * (main10 ? 2U : 1U), width * (main10 ? 2U : 1U)},
        .type = config.pixFormat, .width = width, .height = height,
    };
    for (unsigned index = 0; index < frame_count; ++index) {
        if (fread(pixels, 1, frame_size, input) != frame_size)
            goto finish;
        if (force && index == 3 && nvmpi_encoder_force_idr_fn(encoder) != 0)
            goto finish;
        frame.timestamp = (time_t)index * 1000000 / 24;
        if (nvmpi_encoder_put_frame_fn(encoder, &frame) != 0)
            goto finish;
        nvPacket *packet = NULL;
        if (nvmpi_encoder_get_packet_fn(encoder, &packet, true) != 0 || !packet ||
            packet->payload_size == 0 || packet->payload_size > packet_size ||
            fwrite(packet->payload, 1, packet->payload_size, output) != packet->payload_size)
            goto finish;
        printf("input=%u pts=%lu bytes=%lu key=%lu\n", index, packet->pts,
               packet->payload_size, packet->flags & 1);
        nvmpi_encoder_qEmptyPacket_fn(encoder, packet);
    }
    if (nvmpi_encoder_put_frame_fn(encoder, NULL) == 0) {
        nvPacket *packet = NULL;
        if (nvmpi_encoder_get_packet_fn(encoder, &packet, true) == -2)
            status = 0;
    }

finish:
    if (encoder)
        nvmpi_encoder_close_fn(encoder);
    if (output && fclose(output) != 0)
        status = 1;
    if (input)
        fclose(input);
    free(payloads);
    free(pixels);
    dlclose(library);
    if (status != 0)
        fprintf(stderr, "reference encode failed\n");
    return status;
}
