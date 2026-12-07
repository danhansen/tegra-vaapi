/* Build with the NVIDIA SDK headers and libnvbufsurface/libnvbufsurftransform. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nvbufsurface.h>
#include <nvbufsurftransform.h>

static void check(int ok, const char *step)
{
    if (!ok) {
        fprintf(stderr, "%s failed\n", step);
        exit(1);
    }
}

static void fill(NvBufSurface *surface, unsigned bytes, int subsampled, int precision12)
{
    surface->numFilled = 1;
    check(NvBufSurfaceMap(surface, 0, -1, NVBUF_MAP_WRITE) == 0, "map source");
    NvBufSurfaceParams *image = &surface->surfaceList[0];
    for (unsigned plane = 0; plane < 2; ++plane) {
        unsigned char *base = image->mappedAddr.addr[plane];
        const unsigned pitch = image->planeParams.pitch[plane];
        const unsigned components = plane + 1;
        const unsigned width = plane && subsampled ? 160 : 320;
        const unsigned height = plane && subsampled ? 120 : 240;
        check(base && pitch >= width * components * bytes, "source plane geometry");
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                for (unsigned c = 0; c < components; ++c) {
                    const unsigned value = plane ? (c ? 176 : 48) + (y >= height / 2 ? 12 : 0)
                                                 : (x >= 160 ? 144 : 96);
                    unsigned char *pixel = base + y * pitch + (x * components + c) * bytes;
                    if (bytes == 1)
                        *pixel = value;
                    else {
                        const uint16_t sample = (value << 8) | (precision12 ? (1 + 2 * plane + 2 * c) << 4 : 0);
                        memcpy(pixel, &sample, sizeof(sample));
                    }
                }
            }
        }
    }
    check(NvBufSurfaceSyncForDevice(surface, 0, -1) == 0, "sync source");
    check(NvBufSurfaceUnMap(surface, 0, -1) == 0, "unmap source");
}

int main(int argc, char **argv)
{
    const int subsampled = argc == 5 && !strcmp(argv[4], "420");
    const int output_p012 = argc == 4 && !strcmp(argv[1], "12") && !strcmp(argv[3], "p012");
    if ((argc != 3 && argc != 4 && !subsampled) ||
        (strcmp(argv[1], "8") && strcmp(argv[1], "10") && strcmp(argv[1], "12")) ||
        (!subsampled && !output_p012 && argc == 4 && !strcmp(argv[1], "12"))) {
        fprintf(stderr, "usage: %s 8|10|12 OUTPUT [p012|90|180|270|flipx|flipy|transpose|invtranspose|pc-tv|tv-pc|601-709|709-601|pc-709-tv-601|tv-601-pc-709 [420]]\n", argv[0]);
        return 2;
    }
    static const struct {
        const char *name;
        NvBufSurfTransform_Flip operation;
        int transpose;
    } operations[] = {
        {"90", NvBufSurfTransform_Rotate90, 1},
        {"180", NvBufSurfTransform_Rotate180, 0},
        {"270", NvBufSurfTransform_Rotate270, 1},
        {"flipx", NvBufSurfTransform_FlipX, 0},
        {"flipy", NvBufSurfTransform_FlipY, 0},
        {"transpose", NvBufSurfTransform_Transpose, 1},
        {"invtranspose", NvBufSurfTransform_InvTranspose, 1},
    };
    NvBufSurfTransform_Flip operation = NvBufSurfTransform_None;
    static const struct {
        const char *name;
        int input_709, input_full, output_709, output_full;
    } colors[] = {
        {"pc-tv", 1, 1, 1, 0},
        {"tv-pc", 1, 0, 1, 1},
        {"601-709", 0, 0, 1, 0},
        {"709-601", 1, 0, 0, 0},
        {"pc-709-tv-601", 1, 1, 0, 0},
        {"tv-601-pc-709", 0, 0, 1, 1},
    };
    unsigned color = sizeof(colors) / sizeof(colors[0]);
    int transpose = 0;
    if (argc >= 4 && !output_p012) {
        for (unsigned i = 0; i < sizeof(operations) / sizeof(operations[0]); ++i) {
            if (!strcmp(argv[3], operations[i].name)) {
                operation = operations[i].operation;
                transpose = operations[i].transpose;
                break;
            }
        }
        if (operation == NvBufSurfTransform_None) {
            for (color = 0; color < sizeof(colors) / sizeof(colors[0]); ++color)
                if (!strcmp(argv[3], colors[color].name))
                    break;
            check(color < sizeof(colors) / sizeof(colors[0]), "parse transform or color mode");
        }
    }
    const int ten_bit = !strcmp(argv[1], "10");
    const int twelve_bit = !strcmp(argv[1], "12");
    NvBufSurface *source = NULL, *destination = NULL;
    NvBufSurfaceCreateParams input = {
        .width = 320,
        .height = 240,
        .colorFormat = ten_bit ? NVBUF_COLOR_FORMAT_NV24_10LE : NVBUF_COLOR_FORMAT_NV24,
        .layout = NVBUF_LAYOUT_PITCH,
        .memType = NVBUF_MEM_SURFACE_ARRAY,
    };
    NvBufSurfaceCreateParams output = input;
    output.width = transpose ? 120 : 160;
    output.height = transpose ? 160 : 120;
    output.colorFormat = NVBUF_COLOR_FORMAT_NV12;
    if (twelve_bit && !subsampled) {
        input.colorFormat = NVBUF_COLOR_FORMAT_NV24_12LE_2020;
        output.colorFormat = output_p012 ? NVBUF_COLOR_FORMAT_NV12_12LE_2020 : NVBUF_COLOR_FORMAT_NV12_2020;
    }
    if (color < sizeof(colors) / sizeof(colors[0])) {
        if (colors[color].input_709) {
            if (ten_bit)
                input.colorFormat = colors[color].input_full ? NVBUF_COLOR_FORMAT_NV24_10LE_709_ER
                                                            : NVBUF_COLOR_FORMAT_NV24_10LE_709;
            else
                input.colorFormat = colors[color].input_full ? NVBUF_COLOR_FORMAT_NV24_709_ER
                                                            : NVBUF_COLOR_FORMAT_NV24_709;
        }
        if (colors[color].output_709)
            output.colorFormat = colors[color].output_full ? NVBUF_COLOR_FORMAT_NV12_709_ER
                                                          : NVBUF_COLOR_FORMAT_NV12_709;
        else if (colors[color].output_full)
            output.colorFormat = NVBUF_COLOR_FORMAT_NV12_ER;
    }
    if (subsampled) {
        if (twelve_bit)
            input.colorFormat = NVBUF_COLOR_FORMAT_NV12_12LE;
        else if (ten_bit)
            input.colorFormat = NVBUF_COLOR_FORMAT_NV12_10LE;
        else
            input.colorFormat = NVBUF_COLOR_FORMAT_NV12;
        if (color < sizeof(colors) / sizeof(colors[0]) && colors[color].input_709) {
            if (twelve_bit)
                input.colorFormat = colors[color].input_full ? NVBUF_COLOR_FORMAT_NV12_12LE_709_ER
                                                            : NVBUF_COLOR_FORMAT_NV12_12LE_709;
            else if (ten_bit)
                input.colorFormat = colors[color].input_full ? NVBUF_COLOR_FORMAT_NV12_10LE_709_ER
                                                            : NVBUF_COLOR_FORMAT_NV12_10LE_709;
            else
                input.colorFormat = colors[color].input_full ? NVBUF_COLOR_FORMAT_NV12_709_ER
                                                            : NVBUF_COLOR_FORMAT_NV12_709;
        }
    }
    check(NvBufSurfaceCreate(&source, 1, &input) == 0, "allocate source");
    check(NvBufSurfaceCreate(&destination, 1, &output) == 0, "allocate destination");
    fill(source, ten_bit || twelve_bit ? 2 : 1, subsampled, output_p012);

    NvBufSurfTransformConfigParams session = {.compute_mode = NvBufSurfTransformCompute_VIC};
    check(NvBufSurfTransformSetSessionParams(&session) == NvBufSurfTransformError_Success, "select VIC");
    NvBufSurfTransformParams params = {
        .transform_flag = NVBUFSURF_TRANSFORM_FILTER |
                          (operation != NvBufSurfTransform_None ? NVBUFSURF_TRANSFORM_FLIP : 0),
        .transform_flip = operation,
        .transform_filter = NvBufSurfTransformInter_Default,
    };
    const NvBufSurfTransform_Error status = NvBufSurfTransform(source, destination, &params);
    printf("NvBufSurfTransform returned %d\n", status);
    check(status == NvBufSurfTransformError_Success, "convert input to NV12");

    destination->numFilled = 1;
    FILE *raw = fopen(argv[2], "wb");
    check(raw != NULL, "open output");
    check(NvBufSurfaceMap(destination, 0, -1, NVBUF_MAP_READ) == 0, "map destination");
    check(NvBufSurfaceSyncForCpu(destination, 0, -1) == 0, "sync destination");
    NvBufSurfaceParams *image = &destination->surfaceList[0];
    for (unsigned plane = 0; plane < 2; ++plane) {
        const unsigned char *base = image->mappedAddr.addr[plane];
        const unsigned pitch = image->planeParams.pitch[plane];
        check(base && pitch >= output.width, "destination plane geometry");
        const unsigned width_bytes = output.width * (output_p012 ? 2 : 1);
        for (unsigned y = 0; y < output.height / (plane + 1); ++y)
            check(fwrite(base + y * pitch, 1, width_bytes, raw) == width_bytes, "write destination");
    }
    check(fclose(raw) == 0, "close output");
    check(NvBufSurfaceUnMap(destination, 0, -1) == 0, "unmap destination");
    check(NvBufSurfaceDestroy(destination) == 0, "destroy destination");
    check(NvBufSurfaceDestroy(source) == 0, "destroy source");
    return 0;
}
