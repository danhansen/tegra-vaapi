/* Report VP8 display and decoder state through the public libvpx interface. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vpx/vpx_decoder.h>
#include <vpx/vp8dx.h>

static int inspect(FILE *stream, vpx_codec_ctx_t *codec)
{
    unsigned char file[32], tag[12];
    unsigned index = 0;
    if (fread(file, 1, sizeof(file), stream) != sizeof(file) ||
        memcmp(file, "DKIF\0\0\x20\0VP80", 12))
        return 1;
    size_t count;
    while ((count = fread(tag, 1, sizeof(tag), stream)) != 0) {
        if (count != sizeof(tag))
            return 1;
        uint32_t size = 0;
        for (unsigned i = 0; i < 4; ++i)
            size |= (uint32_t)tag[i] << (8 * i);
        if (!size || size > (1U << 26))
            return 1;
        unsigned char *data = malloc(size);
        if (!data)
            return 1;
        const int bad = fread(data, 1, size, stream) != size ||
            vpx_codec_decode(codec, data, size, NULL, 0) != VPX_CODEC_OK;
        free(data);
        if (bad)
            return 1;

        int refresh = 0, corrupted = 0, quantizer = 0;
        if (vpx_codec_control(codec, VP8D_GET_LAST_REF_UPDATES, &refresh) ||
            vpx_codec_control(codec, VP8D_GET_FRAME_CORRUPTED, &corrupted) || corrupted ||
            vpx_codec_control(codec, VPXD_GET_LAST_QUANTIZER, &quantizer))
            return 1;
        vpx_codec_iter_t iterator = NULL;
        const vpx_image_t *image = vpx_codec_get_frame(codec, &iterator);
        printf("{\"frame\":%u,\"refresh\":%d,\"quantizer\":%d,\"visible\":%d,"
               "\"width\":%u,\"height\":%u}\n", index++, refresh, quantizer, image != NULL,
               image ? image->d_w : 0, image ? image->d_h : 0);
        if (vpx_codec_get_frame(codec, &iterator))
            return 1;
    }
    return !index || ferror(stream);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fputs("usage: vp8-libvpx-oracle input.ivf\n", stderr);
        return 2;
    }
    FILE *stream = fopen(argv[1], "rb");
    if (!stream) {
        perror(argv[1]);
        return 1;
    }
    vpx_codec_ctx_t codec;
    if (vpx_codec_dec_init(&codec, vpx_codec_vp8_dx(), NULL, 0)) {
        fprintf(stderr, "libvpx initialization failed: %s\n", vpx_codec_error(&codec));
        fclose(stream);
        return 1;
    }
    const int result = inspect(stream, &codec);
    if (result)
        fprintf(stderr, "VP8 IVF or decoder state check failed: %s\n", vpx_codec_error(&codec));
    vpx_codec_destroy(&codec);
    fclose(stream);
    return result;
}
