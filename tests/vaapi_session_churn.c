// Keep one VA display across repeated AVC and optional HEVC transcode sessions.
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/sha.h>

static void require(int success, const char *why)
{
    if (!success) {
        fprintf(stderr, "%s\n", why);
        exit(1);
    }
}

static void check(int result, const char *operation)
{
    if (result < 0) {
        char error[AV_ERROR_MAX_STRING_SIZE];
        fprintf(stderr, "%s: %s\n", operation, av_make_error_string(error, sizeof(error), result));
        exit(1);
    }
}

static enum AVPixelFormat select_vaapi(AVCodecContext *codec, const enum AVPixelFormat *formats)
{
    (void)codec;
    for (; *formats != AV_PIX_FMT_NONE; ++formats)
        if (*formats == AV_PIX_FMT_VAAPI)
            return AV_PIX_FMT_VAAPI;
    return AV_PIX_FMT_NONE;
}

static unsigned count_fds(void)
{
    DIR *directory = opendir("/proc/self/fd");
    require(directory != NULL, "Could not inspect open file descriptors");
    unsigned count = 0;
    for (struct dirent *entry; (entry = readdir(directory));)
        if (entry->d_name[0] != '.')
            ++count;
    closedir(directory);
    return count;
}

static AVCodecContext *open_encoder(const AVFrame *frame, enum AVCodecID id)
{
    const AVCodec *codec = avcodec_find_encoder_by_name(id == AV_CODEC_ID_HEVC ? "hevc_vaapi" : "h264_vaapi");
    require(codec != NULL, "FFmpeg lacks the required VAAPI encoder");
    AVCodecContext *encoder = avcodec_alloc_context3(codec);
    require(encoder != NULL, "Could not allocate the encoder");
    encoder->hw_frames_ctx = av_buffer_ref(frame->hw_frames_ctx);
    require(encoder->hw_frames_ctx != NULL, "Could not retain the decoder's VA frame pool");
    encoder->width = frame->width;
    encoder->height = frame->height;
    encoder->pix_fmt = AV_PIX_FMT_VAAPI;
    const AVHWFramesContext *frames = (const AVHWFramesContext *)frame->hw_frames_ctx->data;
    encoder->profile = id == AV_CODEC_ID_H264 ? AV_PROFILE_H264_MAIN :
        frames->sw_format == AV_PIX_FMT_P010 ? AV_PROFILE_HEVC_MAIN_10 : AV_PROFILE_HEVC_MAIN;
    encoder->framerate = (AVRational){24, 1};
    encoder->time_base = (AVRational){1, 24};
    encoder->gop_size = 12;
    encoder->max_b_frames = 0;
    encoder->refs = 1;
    check(av_opt_set(encoder->priv_data, "rc_mode", "CQP", 0), "set CQP");
    check(av_opt_set_int(encoder->priv_data, "qp", 24, 0), "set entropy QP");
    check(avcodec_open2(encoder, codec, NULL), "open VAAPI encoder");
    return encoder;
}

struct Run {
    enum AVCodecID codec;
    AVCodecContext *encoder;
    AVFrame *frame;
    AVPacket *output;
    struct AVSHA *sha;
    unsigned frames, packets;
};

static void receive_encoded(struct Run *run, int flushing)
{
    for (;;) {
        const int result = avcodec_receive_packet(run->encoder, run->output);
        if (result == (flushing ? AVERROR_EOF : AVERROR(EAGAIN)))
            return;
        check(result, "receive encoded packet");
        require(run->output->size > 0, "Encoder emitted an empty packet");
        av_sha_update(run->sha, run->output->data, run->output->size);
        ++run->packets;
        av_packet_unref(run->output);
    }
}

static void receive_decoded(AVCodecContext *decoder, struct Run *run, int flushing)
{
    for (;;) {
        const int result = avcodec_receive_frame(decoder, run->frame);
        if (result == (flushing ? AVERROR_EOF : AVERROR(EAGAIN)))
            return;
        check(result, "receive decoded frame");
        require(run->frame->format == AV_PIX_FMT_VAAPI && run->frame->hw_frames_ctx,
                "Decoder returned a software frame");
        if (!run->encoder)
            run->encoder = open_encoder(run->frame, run->codec);
        run->frame->pts = run->frames++;
        check(avcodec_send_frame(run->encoder, run->frame), "submit decoded VA surface to encoder");
        av_frame_unref(run->frame);
        receive_encoded(run, 0);
    }
}

static void transcode(AVBufferRef *device, const char *input, enum AVCodecID id,
                      unsigned expected, uint8_t digest[32])
{
    AVFormatContext *format = NULL;
    check(avformat_open_input(&format, input, NULL, NULL), "open fixture");
    check(avformat_find_stream_info(format, NULL), "read fixture information");
    const int stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    check(stream, "find video stream");
    const AVCodecParameters *parameters = format->streams[stream]->codecpar;
    require(parameters->codec_id == id, "Unexpected fixture codec");

    const AVCodec *codec = avcodec_find_decoder(parameters->codec_id);
    require(codec != NULL, "FFmpeg lacks the required native decoder");
    AVCodecContext *decoder = avcodec_alloc_context3(codec);
    require(decoder != NULL, "Could not allocate a decoder");
    check(avcodec_parameters_to_context(decoder, parameters), "copy decoder parameters");
    decoder->get_format = select_vaapi;
    decoder->thread_count = 1;
    decoder->hw_device_ctx = av_buffer_ref(device);
    require(decoder->hw_device_ctx != NULL, "Could not retain VA device");
    check(avcodec_open2(decoder, codec, NULL), "open hardware decoder");

    struct Run run = {.codec = parameters->codec_id, .frame = av_frame_alloc(),
                      .output = av_packet_alloc(), .sha = av_sha_alloc()};
    AVPacket *packet = av_packet_alloc();
    require(run.frame && run.output && run.sha && packet, "Could not allocate test frame or packet storage");
    check(av_sha_init(run.sha, 256), "initialize SHA-256");
    for (;;) {
        const int result = av_read_frame(format, packet);
        if (result == AVERROR_EOF)
            break;
        check(result, "read AVC fixture packet");
        if (packet->stream_index == stream) {
            check(avcodec_send_packet(decoder, packet), "submit compressed packet");
            receive_decoded(decoder, &run, 0);
        }
        av_packet_unref(packet);
    }
    check(avcodec_send_packet(decoder, NULL), "flush decoder");
    receive_decoded(decoder, &run, 1);
    require(run.encoder != NULL, "No VAAPI frames reached the encoder");
    check(avcodec_send_frame(run.encoder, NULL), "flush encoder");
    receive_encoded(&run, 1);
    require(run.frames == expected && run.packets == expected, "Wrong decoded or encoded frame count");
    av_sha_final(run.sha, digest);

    av_packet_free(&packet);
    av_packet_free(&run.output);
    av_frame_free(&run.frame);
    av_free(run.sha);
    avcodec_free_context(&run.encoder);
    avcodec_free_context(&decoder);
    avformat_close_input(&format);
}

int main(int argc, char **argv)
{
    if (argc != 5 && argc != 7) {
        fprintf(stderr, "usage: %s DRM_NODE AVC_FIXTURE FRAMES ROUNDS [HEVC_FIXTURE HEVC_FRAMES]\n", argv[0]);
        return 2;
    }
    const unsigned inputs = argc == 7 ? 2 : 1;
    const char *fixtures[] = {argv[2], argc == 7 ? argv[5] : NULL};
    const enum AVCodecID codecs[] = {AV_CODEC_ID_H264, AV_CODEC_ID_HEVC};
    const unsigned expected[] = {strtoul(argv[3], NULL, 10), argc == 7 ? strtoul(argv[6], NULL, 10) : 0};
    const unsigned rounds = strtoul(argv[4], NULL, 10);
    require(expected[0] && rounds && (inputs == 1 || expected[1]), "Frame and round counts must be positive");

    AVBufferRef *device = NULL;
    check(av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, argv[1], NULL, 0), "open VA display");
    uint8_t reference[2][32], digest[2][32];
    unsigned baseline_fds = 0;
    for (unsigned round = 0; round <= rounds; ++round) {
        fprintf(stderr, "tegra-session-begin %u\n", round);
        for (unsigned input = 0; input < inputs; ++input)
            transcode(device, fixtures[input], codecs[input], expected[input], digest[input]);
        fprintf(stderr, "tegra-session-return %u\n", round);
        // The worker can still be releasing its last completed Job after
        // notifying the VA caller. Count only after an idle interval.
        struct timespec idle = {.tv_nsec = 100000000};
        while (nanosleep(&idle, &idle) < 0)
            require(errno == EINTR, "Could not wait for idle worker teardown");
        fprintf(stderr, "tegra-session-end %u\n", round);
        // Warm up retained driver workspace before comparing the rounds.
        const unsigned fds = count_fds();
        if (!round)
            baseline_fds = fds;
        require(fds == baseline_fds, "Open descriptor count changed after session teardown");
        for (unsigned input = 0; input < inputs; ++input) {
            if (!round)
                memcpy(reference[input], digest[input], sizeof(digest[input]));
            require(!memcmp(reference[input], digest[input], sizeof(digest[input])),
                    "Session changed the encoded packet digest");
            printf("Round %u, %u frames, %u open FDs, SHA-256 ", round, expected[input], fds);
            for (unsigned i = 0; i < sizeof(digest[input]); ++i)
                printf("%02x", digest[input][i]);
            putchar('\n');
        }
    }
    av_buffer_unref(&device);
    return 0;
}
